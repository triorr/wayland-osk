/* osk.c - minimal on-screen keyboard for Wayland.
 * wlr-layer-shell floats it above windows without taking focus;
 * Linux uinput injects the key presses, so it does not depend on the
 * compositor having a virtual-keyboard protocol (KWin has none). */
#define _GNU_SOURCE
#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <xkbcommon/xkbcommon.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "layer-shell-client-protocol.h"
#include "relative-pointer-client-protocol.h"
#include "cursor-shape-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"

#define WIDTH 900                 /* floating keyboard width */
#define BAR 30                    /* drag bar height */
#define KEYS_H 300
#define HEIGHT (BAR + KEYS_H)
#define CLOSE_W 50
#define LAYOUT_W 64               /* layout button, left of the bar */
#define ROWS 6
#define MAXKEYS 20

/* label (NULL = taken from the active keyboard layout), evdev code,
 * width in units. Code 0 is an empty gap. Every row adds up to 18.25. */
struct key { const char *label; uint32_t code; float width; };

#define K(l, c)      { l, KEY_##c, 1 }
#define W(l, c, w)   { l, KEY_##c, w }
#define P(c)         { NULL, KEY_##c, 1 }      /* printable key */
#define PW(c, w)     { NULL, KEY_##c, w }
#define GAP(w)       { "", 0, w }

/* Codes are physical key positions. The characters on printable keys are
 * looked up in the active xkb layout, so they match what the key types. */
static const struct key rows[ROWS][MAXKEYS] = {
    { K("Esc",ESC), GAP(1), K("F1",F1), K("F2",F2), K("F3",F3), K("F4",F4),
      GAP(.5), K("F5",F5), K("F6",F6), K("F7",F7), K("F8",F8), GAP(.5),
      K("F9",F9), K("F10",F10), K("F11",F11), K("F12",F12),
      GAP(.25), K("PrtSc",SYSRQ), K("ScrLk",SCROLLLOCK), K("Pause",PAUSE) },
    { P(GRAVE), P(1), P(2), P(3), P(4), P(5), P(6), P(7), P(8), P(9), P(0),
      P(MINUS), P(EQUAL), W("Bksp",BACKSPACE,2),
      GAP(.25), K("Ins",INSERT), K("Home",HOME), K("PgUp",PAGEUP) },
    { W("Tab",TAB,1.5), P(Q), P(W), P(E), P(R), P(T), P(Y), P(U), P(I),
      P(O), P(P), P(LEFTBRACE), P(RIGHTBRACE), PW(BACKSLASH,1.5),
      GAP(.25), K("Del",DELETE), K("End",END), K("PgDn",PAGEDOWN) },
    { W("Caps",CAPSLOCK,1.75), P(A), P(S), P(D), P(F), P(G), P(H), P(J),
      P(K), P(L), P(SEMICOLON), P(APOSTROPHE), W("Enter",ENTER,2.25),
      GAP(3.25) },
    { W("Shift",LEFTSHIFT,1.25), P(102ND), P(Z), P(X), P(C), P(V), P(B),
      P(N), P(M), P(COMMA), P(DOT), P(SLASH), W("Shift",RIGHTSHIFT,2.75),
      GAP(1.25), K("",UP), GAP(1) },
    { W("Ctrl",LEFTCTRL,1.25), W("Super",LEFTMETA,1.25),
      W("Alt",LEFTALT,1.25), W("Space",SPACE,6.25),
      W("AltGr",RIGHTALT,1.25), W("Super",RIGHTMETA,1.25),
      W("Menu",COMPOSE,1.25), W("Ctrl",RIGHTCTRL,1.25),
      GAP(.25), K("",LEFT), K("",DOWN), K("",RIGHT) },
};

/* One-shot modifiers: tap to arm, applied to the next normal key. */
static const int modifiers[] = {
    KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
    KEY_LEFTALT, KEY_RIGHTALT, KEY_LEFTMETA, KEY_RIGHTMETA,
};
#define NMODS ((int)(sizeof modifiers / sizeof *modifiers))

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_surface *surface;
static struct zwlr_layer_shell_v1 *layer_shell;
static int uinput_fd = -1;

static int width, caps;
static volatile sig_atomic_t running = 1;
/* Bit i set = modifiers[i] is held down by us. Latched modifiers are
 * released after the next normal key; locked ones stay until tapped again. */
static unsigned armed, locked;
/* Latched modifiers that were still latched when the pointer left the
 * window: the user has probably used them outside. Tapping one of those
 * releases it instead of locking it. */
static unsigned used_outside;
static const struct key *held;
static double px, py;

/* Floating position: distance from the top-left of the usable screen. */
static struct zwlr_layer_surface_v1 *layer_surface;
static int screen_w, screen_h, pos_x, pos_y;
static struct zwp_relative_pointer_manager_v1 *relative_manager;
static int dragging;
static int tray_ok;                 /* registered with a system tray */
static void hide_keyboard(void);
static struct wp_cursor_shape_manager_v1 *shape_manager;
static struct xdg_wm_base *wm_base;
static struct zxdg_decoration_manager_v1 *deco_manager;
static struct wl_surface *about_surface;  /* the About window, while open */
static struct wl_surface *ptr_surface;    /* surface under the pointer */
static void about_click(double x, double y);
static void show_about_notification(void);
static struct wp_cursor_shape_device_v1 *shape_device;
static double drag_x, drag_y;   /* where the drag wants the window */
static double grab_x, grab_y;   /* touch only: where the finger landed */
static int start_x, start_y;    /* touch only: position at that moment */

static int mod_index(uint32_t code)
{
    for (int i = 0; i < NMODS; i++)
        if ((uint32_t)modifiers[i] == code) return i;
    return -1;
}

/* ---------- keyboard layouts ---------- */

struct layout { char name[40], variant[40]; };

static struct layout layouts[16] = { { "us", "" } };
static int nlayouts = 1, cur_layout;
static char kb_model[40] = "pc105", kb_options[200];
static char layout_tag[8] = "US";
static void next_layout(void);

/* Text for every printable key under each modifier state:
 * index bit 0 = Shift, bit 1 = AltGr, bit 2 = Caps Lock. */
static char dyn[ROWS][MAXKEYS][8][16];

static const char *dead_char(xkb_keysym_t sym)
{
    switch (sym) {
    case XKB_KEY_dead_grave:      return "`";
    case XKB_KEY_dead_acute:      return "\u00b4";
    case XKB_KEY_dead_circumflex: return "^";
    case XKB_KEY_dead_tilde:      return "~";
    case XKB_KEY_dead_diaeresis:  return "\u00a8";
    case XKB_KEY_dead_cedilla:    return "\u00b8";
    case XKB_KEY_dead_abovering:  return "\u00b0";
    case XKB_KEY_dead_caron:      return "\u02c7";
    default:                      return "\u25cc";
    }
}

static void make_label(struct xkb_state *st, xkb_keycode_t kc, char *out,
                       size_t n)
{
    out[0] = 0;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(st, kc);
    if (sym == XKB_KEY_NoSymbol) return;

    char buf[16];
    int len = xkb_state_key_get_utf8(st, kc, buf, sizeof buf);
    if (len <= 0 || (unsigned char)buf[0] < 32) {
        if (sym >= 0xfe50 && sym <= 0xfe9f) /* dead keys type nothing */
            snprintf(out, n, "%s", dead_char(sym));
        return;
    }
    /* A combining mark alone draws oddly (Arabic vowel signs): put it on
     * a dotted circle, like keyboard charts do. */
    GUnicodeType t = g_unichar_type(g_utf8_get_char(buf));
    if (t == G_UNICODE_NON_SPACING_MARK || t == G_UNICODE_ENCLOSING_MARK ||
        t == G_UNICODE_SPACING_MARK)
        snprintf(out, n, "\u25cc%s", buf);
    else
        snprintf(out, n, "%s", buf);
}

static struct xkb_keymap *load_keymap(struct xkb_context *ctx,
                                      struct xkb_rule_names *names)
{
    struct xkb_keymap *map = xkb_keymap_new_from_names(ctx, names, 0);
    if (!map && names->options) { /* odd options must not break labels */
        names->options = NULL;
        map = xkb_keymap_new_from_names(ctx, names, 0);
    }
    if (!map) {
        fprintf(stderr, "note: unknown layout '%s', showing US\n",
                names->layout);
        names->layout = "us";
        names->variant = NULL;
        map = xkb_keymap_new_from_names(ctx, names, 0);
    }
    return map;
}

static void build_labels(void)
{
    const struct layout *l = &layouts[cur_layout];
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = {
        .rules = "evdev", .model = kb_model, .layout = l->name,
        .variant = l->variant[0] ? l->variant : NULL,
        .options = kb_options[0] ? kb_options : NULL,
    };
    struct xkb_keymap *map = load_keymap(ctx, &names);
    if (!map) { xkb_context_unref(ctx); return; }

    for (int c = 0; c < 8; c++) {
        struct xkb_state *st = xkb_state_new(map);
        if (c & 1) xkb_state_update_key(st, KEY_LEFTSHIFT + 8, XKB_KEY_DOWN);
        if (c & 2) xkb_state_update_key(st, KEY_RIGHTALT + 8, XKB_KEY_DOWN);
        if (c & 4) {
            xkb_state_update_key(st, KEY_CAPSLOCK + 8, XKB_KEY_DOWN);
            xkb_state_update_key(st, KEY_CAPSLOCK + 8, XKB_KEY_UP);
        }
        for (int r = 0; r < ROWS; r++)
            for (int i = 0; i < MAXKEYS && rows[r][i].width; i++)
                if (!rows[r][i].label && rows[r][i].code)
                    make_label(st, rows[r][i].code + 8, dyn[r][i][c], 16);
        xkb_state_unref(st);
    }
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);

    /* Short tag for the button: "fr" -> FR, "ara" -> AR. */
    const char *tag = !strcmp(l->name, "ara") ? "ar" : l->name;
    size_t n = 0;
    for (; tag[n] && n < 3; n++) layout_tag[n] = toupper((unsigned char)tag[n]);
    layout_tag[n] = 0;
}

/* ---------- drawing ---------- */

/* Position of key i in row r, as a rectangle in surface pixels. */
static void key_rect(int r, int i, double *x, double *y, double *w, double *h)
{
    double total = 0, before = 0;
    for (int k = 0; k < MAXKEYS && rows[r][k].width; k++) {
        if (k < i) before += rows[r][k].width;
        total += rows[r][k].width;
    }
    *x = before / total * width;
    *w = rows[r][i].width / total * width;
    *h = (double)KEYS_H / ROWS;
    *y = BAR + r * *h;
}

static void buffer_release(void *data, struct wl_buffer *buf)
{
    wl_buffer_destroy(buf);
}
static const struct wl_buffer_listener buffer_listener = { buffer_release };

/* Arrows are drawn as shapes: cairo's simple text API does no font
 * fallback, so arrow characters break with some fonts. */
static void draw_arrow(cairo_t *cr, uint32_t code, double cx, double cy)
{
    double angle = code == KEY_UP ? 0 : code == KEY_RIGHT ? 1 :
                   code == KEY_DOWN ? 2 : 3; /* quarter turns */
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, angle * 1.57079632679);
    cairo_move_to(cr, 0, -7);
    cairo_line_to(cr, 8, 6);
    cairo_line_to(cr, -8, 6);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_restore(cr);
}

size_t utf8_codepoint_len(const char *s) {
    size_t count = 0;
    while (*s) {
        // Increment only on leading bytes (ignore 10xxxxxx continuation bytes)
        if ((*s & 0xC0) != 0x80) {
            count++;
        }
        s++;
    }
    return count;
}

/* Pango, not cairo's built-in text: it picks a font that has the glyphs
 * (Arabic, accents...) and shapes them correctly. */
static void text_at(cairo_t *cr, const char *text, double cx, double cy,
                    int px, int scale )
{
    PangoLayout *pl = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, "Sans");
    size_t length = utf8_codepoint_len(text);
    float font_scale = length > 2 || scale < 2 ? 1.0 : 2.0;
    
    
    pango_font_description_set_absolute_size(fd, font_scale * px * PANGO_SCALE);
    pango_layout_set_font_description(pl, fd);
    pango_font_description_set_weight (fd, PANGO_WEIGHT_BOLD);
    pango_layout_set_text(pl, text, -1);
    int w, h;
    pango_layout_get_pixel_size(pl, &w, &h);
    cairo_move_to(cr, cx - w / 2.0, cy - h / 2.0);
    pango_cairo_show_layout(cr, pl);
    pango_font_description_free(fd);
    g_object_unref(pl);
}

static void draw_bar(cairo_t *cr)
{
    double g = dragging ? 0.50 : 0.20;
    cairo_set_source_rgb(cr, g, g, g + 0.06);
    cairo_rectangle(cr, LAYOUT_W + 3, 3, width - LAYOUT_W - CLOSE_W - 6,
                    BAR - 3);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.22, 0.32, 0.55);
    cairo_rectangle(cr, 3, 3, LAYOUT_W - 6, BAR - 3);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.55, 0.18, 0.18);
    cairo_rectangle(cr, width - CLOSE_W + 3, 3, CLOSE_W - 6, BAR - 3);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 1, 1, 1);
    text_at(cr, layout_tag, LAYOUT_W / 2.0, BAR / 2.0 + 1.5, 14, 1);
    text_at(cr, "Drag to move", (LAYOUT_W + width - CLOSE_W) / 2.0,
            BAR / 2.0 + 1.5, 14, 1);
    text_at(cr, "X", width - CLOSE_W / 2.0, BAR / 2.0 + 1.5, 14, 1);
}

/* A fresh buffer per redraw: not fast, but short and correct. */
static void draw(void)
{
    if (!surface) return; /* hidden */
    int stride = width * 4, size = stride * HEIGHT;
    int fd = memfd_create("osk", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) { perror("shm"); exit(1); }
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) { perror("mmap"); exit(1); }

    cairo_surface_t *cs = cairo_image_surface_create_for_data(
        mem, CAIRO_FORMAT_ARGB32, width, HEIGHT, stride);
    cairo_t *cr = cairo_create(cs);
    cairo_set_source_rgb(cr, 0.12, 0.12, 0.14);
    cairo_paint(cr);
    draw_bar(cr);

    for (int r = 0; r < ROWS; r++)
        for (int i = 0; i < MAXKEYS && rows[r][i].width; i++) {
            const struct key *k = &rows[r][i];
            if (!k->code) continue;
            double x, y, w, h;
            key_rect(r, i, &x, &y, &w, &h);
            int m = mod_index(k->code);
            int lit = k == held || (m >= 0 && (armed & (1u << m))) ||
                      (k->code == KEY_CAPSLOCK && caps);
            double g = lit ? 0.50 : 0.26;
            if (m >= 0 && (locked & (1u << m)))
                cairo_set_source_rgb(cr, 0.25, 0.45, 0.80); /* locked */
            else
                cairo_set_source_rgb(cr, g, g, g + 0.04);
            cairo_rectangle(cr, x + 3, y + 3, w - 6, h - 6);
            cairo_fill(cr);

            int sh = (armed & ((1u << mod_index(KEY_LEFTSHIFT)) |
                               (1u << mod_index(KEY_RIGHTSHIFT)))) != 0;
            int ag = (armed & (1u << mod_index(KEY_RIGHTALT))) != 0;
            const char *label = k->label ? k->label
                                         : dyn[r][i][sh | ag << 1 | caps << 2];
            cairo_set_source_rgb(cr, 1, 1, 1);
            if (r<1)
                text_at(cr, label, x + w / 2, y + h / 2, 15, 0);
            else
                text_at(cr, label, x + w / 2, y + h / 2, 15, 2);

            if (k->code == KEY_UP || k->code == KEY_DOWN ||
                k->code == KEY_LEFT || k->code == KEY_RIGHT)
                draw_arrow(cr, k->code, x + w / 2, y + h / 2);
        }
    cairo_destroy(cr);
    cairo_surface_destroy(cs);

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, width, HEIGHT, stride, WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buf, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    munmap(mem, size);
    close(fd);

    wl_surface_attach(surface, buf, 0, 0);
    wl_surface_damage(surface, 0, 0, width, HEIGHT);
    wl_surface_commit(surface);
}

/* ---------- key injection ---------- */

static void emit(int type, int code, int value)
{
    struct input_event ev = { .type = type, .code = code, .value = value };
    if (write(uinput_fd, &ev, sizeof ev) != sizeof ev) perror("uinput write");
}

static void send_key(int code, int down)
{
    emit(EV_KEY, code, down);
    emit(EV_SYN, SYN_REPORT, 0);
}

/* Create a kernel input device that looks like a real keyboard. */
static void uinput_init(void)
{
    uinput_fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (uinput_fd < 0) { perror("/dev/uinput"); exit(1); }

    int ok = ioctl(uinput_fd, UI_SET_EVBIT, EV_KEY) == 0;
    for (int r = 0; r < ROWS; r++)
        for (int i = 0; i < MAXKEYS && rows[r][i].width; i++)
            if (rows[r][i].code)
                ok &= ioctl(uinput_fd, UI_SET_KEYBIT, rows[r][i].code) == 0;

    struct uinput_setup setup = { .id = { .bustype = BUS_VIRTUAL } };
    strcpy(setup.name, "simple-osk");
    ok &= ioctl(uinput_fd, UI_DEV_SETUP, &setup) == 0;
    ok &= ioctl(uinput_fd, UI_DEV_CREATE) == 0;
    if (!ok) { perror("uinput setup"); exit(1); }
}

/* Let go of latched modifiers; with all set, of locked ones too. */
static void release_modifiers(int all)
{
    for (int i = 0; i < NMODS; i++) {
        unsigned bit = 1u << i;
        if ((armed & bit) && (all || !(locked & bit))) {
            send_key(modifiers[i], 0);
            armed &= ~bit;
            locked &= ~bit;
            used_outside &= ~bit;
        }
    }
}

/* ---------- moving ---------- */

static int clamp(int v, int max)
{
    if (max < 0) max = 0;
    return v < 0 ? 0 : v > max ? max : v;
}

static void move_to_drag(void)
{
    int nx = clamp((int)drag_x, screen_w - width);
    int ny = clamp((int)drag_y, screen_h - HEIGHT);
    if (nx == pos_x && ny == pos_y) return;
    pos_x = nx;
    pos_y = ny;
    zwlr_layer_surface_v1_set_margin(layer_surface, pos_y, 0, 0, pos_x);
    wl_surface_commit(surface);
}

/* The key stays down while the button or finger does, so the focused
 * application auto-repeats arrows, Backspace and so on. */
static void press(double x, double y)
{
    if (held || dragging) return; /* one key at a time */
    if (y < BAR) {
        if (x >= width - CLOSE_W) {
            /* With a tray icon the X hides the keyboard; without one
             * there would be no way to get it back, so it quits. */
            if (tray_ok) hide_keyboard();
            else running = 0;
        } else if (x < LAYOUT_W) {
            next_layout();
        } else {
            dragging = 1;
            drag_x = pos_x;
            drag_y = pos_y;
            start_x = pos_x;
            start_y = pos_y;
            grab_x = x;
            grab_y = y;
            draw();
        }
        return;
    }
    for (int r = 0; r < ROWS; r++)
        for (int i = 0; i < MAXKEYS && rows[r][i].width; i++) {
            double kx, ky, w, h;
            key_rect(r, i, &kx, &ky, &w, &h);
            if (x < kx || x >= kx + w || y < ky || y >= ky + h) continue;
            if (!rows[r][i].code) return;
            held = &rows[r][i];

            int m = mod_index(held->code);
            if (m < 0) {
                send_key(held->code, 1);
            } else {
                /* Taps cycle: off -> latched (next key only) -> locked ->
                 * off. The modifier really is held down meanwhile, so it
                 * also applies to mouse clicks and drags in other windows
                 * (Ctrl+click, column selection...). */
                unsigned bit = 1u << m;
                if (!(armed & bit)) {
                    send_key(held->code, 1);
                    armed |= bit;
                    used_outside &= ~bit;
                } else if (!(locked & bit) && !(used_outside & bit)) {
                    locked |= bit;
                } else {
                    send_key(held->code, 0);
                    armed &= ~bit;
                    locked &= ~bit;
                    used_outside &= ~bit;
                }
            }
            draw();
            return;
        }
}

static void release(void)
{
    if (dragging) {
        dragging = 0;
        draw();
    }
    if (!held) return;
    if (mod_index(held->code) < 0) {
        send_key(held->code, 0);
        release_modifiers(0);
        if (held->code == KEY_CAPSLOCK) caps = !caps;
    }
    held = NULL;
    draw();
}

/* ---------- pointer and touch input ---------- */

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
    ptr_surface = s;
    px = wl_fixed_to_double(x);
    py = wl_fixed_to_double(y);
    /* Show the normal arrow, using the user's own cursor theme. */
    if (shape_device)
        wp_cursor_shape_device_v1_set_shape(shape_device, serial,
            WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s)
{
    int in_about = ptr_surface && ptr_surface == about_surface;
    ptr_surface = NULL;
    if (in_about) return;
    /* Leaving while dragging the window itself does not count. */
    if (!dragging) used_outside |= armed & ~locked;
    release();
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t,
                       wl_fixed_t x, wl_fixed_t y)
{
    px = wl_fixed_to_double(x);
    py = wl_fixed_to_double(y);
}
static void ptr_button(void *d, struct wl_pointer *p, uint32_t serial,
                       uint32_t t, uint32_t button, uint32_t state)
{
    if (button != BTN_LEFT) return;
    if (ptr_surface && ptr_surface == about_surface) { /* not a key press */
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) about_click(px, py);
        return;
    }
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) press(px, py);
    else release();
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t,
                     uint32_t axis, wl_fixed_t value) {}
static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion,
    .button = ptr_button, .axis = ptr_axis,
};

static int32_t finger = -1;

/* Mouse dragging uses raw deltas. Surface coordinates are no good here:
 * the surface itself is moving, and compositors differ in how they report
 * them during a drag. */
static void relative_motion(void *d, struct zwp_relative_pointer_v1 *rp,
                            uint32_t time_hi, uint32_t time_lo,
                            wl_fixed_t dx, wl_fixed_t dy,
                            wl_fixed_t raw_dx, wl_fixed_t raw_dy)
{
    if (!dragging || finger != -1) return;
    drag_x += wl_fixed_to_double(dx);
    drag_y += wl_fixed_to_double(dy);
    move_to_drag();
}
static const struct zwp_relative_pointer_v1_listener relative_listener = {
    relative_motion,
};
static void touch_down(void *d, struct wl_touch *t, uint32_t serial,
                       uint32_t time, struct wl_surface *s, int32_t id,
                       wl_fixed_t x, wl_fixed_t y)
{
    if (s && s == about_surface) { /* not a key press */
        about_click(wl_fixed_to_double(x), wl_fixed_to_double(y));
        return;
    }
    if (finger != -1) return;
    finger = id;
    press(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void touch_up(void *d, struct wl_touch *t, uint32_t serial,
                     uint32_t time, int32_t id)
{
    if (id != finger) return;
    finger = -1;
    release();
}
static void touch_motion(void *d, struct wl_touch *t, uint32_t time,
                         int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    if (id != finger || !dragging) return;
    drag_x = start_x + wl_fixed_to_double(x) - grab_x;
    drag_y = start_y + wl_fixed_to_double(y) - grab_y;
    move_to_drag();
}
static void touch_frame(void *d, struct wl_touch *t) {}
static void touch_cancel(void *d, struct wl_touch *t)
{
    finger = -1;
    release();
}
static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion,
    .frame = touch_frame, .cancel = touch_cancel,
};

/* Devices can be unplugged and replugged, so handle both directions. */
static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
    static struct wl_pointer *pointer;
    static struct wl_touch *touch;
    static struct zwp_relative_pointer_v1 *relative;

    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
        if (shape_manager)
            shape_device = wp_cursor_shape_manager_v1_get_pointer(
                shape_manager, pointer);
        relative = zwp_relative_pointer_manager_v1_get_relative_pointer(
            relative_manager, pointer);
        zwp_relative_pointer_v1_add_listener(relative, &relative_listener,
                                             NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) {
        release();
        if (shape_device)
            wp_cursor_shape_device_v1_destroy(shape_device);
        shape_device = NULL;
        zwp_relative_pointer_v1_destroy(relative);
        wl_pointer_destroy(pointer);
        pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) {
        touch = wl_seat_get_touch(s);
        wl_touch_add_listener(touch, &touch_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch) {
        finger = -1;
        release();
        wl_touch_destroy(touch);
        touch = NULL;
    }
}
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps,
};

/* ---------- setup ---------- */

static void layer_configure(void *d, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t w, uint32_t h)
{
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (!screen_w) {
        /* First configure: we asked to fill the screen, so this is its
         * size. Now shrink to a floating window, bottom centre. */
        screen_w = w;
        screen_h = h;
        width = screen_w < WIDTH ? screen_w : WIDTH;
        pos_x = (screen_w - width) / 2;
        pos_y = clamp(screen_h - HEIGHT - 20, screen_h);
        zwlr_layer_surface_v1_set_size(ls, width, HEIGHT);
        zwlr_layer_surface_v1_set_anchor(ls,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        zwlr_layer_surface_v1_set_margin(ls, pos_y, 0, 0, pos_x);
        wl_surface_commit(surface);
        return;
    }
    width = w;
    draw();
}
static void layer_closed(void *d, struct zwlr_layer_surface_v1 *ls)
{
    running = 0;
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {
    layer_configure, layer_closed,
};

/* ---------- show / hide ---------- */

static void hide_keyboard(void)
{
    if (!surface) return;
    if (held && mod_index(held->code) < 0) send_key(held->code, 0);
    held = NULL;
    release_modifiers(1); /* never leave a modifier stuck down */
    dragging = 0;
    zwlr_layer_surface_v1_destroy(layer_surface);
    wl_surface_destroy(surface);
    if (ptr_surface == surface) ptr_surface = NULL;
    layer_surface = NULL;
    surface = NULL;
}

static void show_keyboard(void)
{
    if (surface || !screen_w) return;
    surface = wl_compositor_create_surface(compositor);
    layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "osk");
    zwlr_layer_surface_v1_set_size(layer_surface, width, HEIGHT);
    zwlr_layer_surface_v1_set_anchor(layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_margin(layer_surface, pos_y, 0, 0, pos_x);
    zwlr_layer_surface_v1_add_listener(layer_surface, &layer_listener, NULL);
    wl_surface_commit(surface); /* drawn when the configure event arrives */
}

static void toggle_keyboard(void)
{
    if (surface) hide_keyboard();
    else show_keyboard();
}

/* ---------- system tray (StatusNotifierItem over D-Bus) ---------- */
/* Plasma, and most other desktops, show icons registered this way. */

#define ICON 32
static unsigned char icon_argb[ICON * ICON * 4];
static sd_bus *bus;

/* Draw a small keyboard. The tray wants straight ARGB, bytes A,R,G,B. */
static void make_icon(void)
{
    cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                     ICON, ICON);
    cairo_t *cr = cairo_create(cs);
    cairo_set_source_rgb(cr, 0.90, 0.90, 0.90);
    cairo_rectangle(cr, 2, 7, 28, 19);
    cairo_fill_preserve(cr);
    cairo_set_source_rgb(cr, 0.20, 0.20, 0.22);
    cairo_set_line_width(cr, 1.6);
    cairo_stroke(cr);
    for (int row = 0; row < 2; row++)
        for (int i = 0; i < 6; i++)
            cairo_rectangle(cr, 5 + i * 4, 10 + row * 4.5, 2.6, 2.6);
    cairo_rectangle(cr, 9, 19.5, 14, 3);
    cairo_fill(cr);
    cairo_surface_flush(cs);

    const uint32_t *px = (const uint32_t *)cairo_image_surface_get_data(cs);
    for (int i = 0; i < ICON * ICON; i++) {
        uint32_t p = px[i], a = p >> 24;
        uint32_t r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
        if (a) { r = r * 255 / a; g = g * 255 / a; b = b * 255 / a; }
        icon_argb[i * 4 + 0] = a;
        icon_argb[i * 4 + 1] = r;
        icon_argb[i * 4 + 2] = g;
        icon_argb[i * 4 + 3] = b;
    }
    cairo_destroy(cr);
    cairo_surface_destroy(cs);
}

static int append_pixmaps(sd_bus_message *reply)
{
    int r = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'r', "iiay");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "ii", ICON, ICON);
    if (r < 0) return r;
    r = sd_bus_message_append_array(reply, 'y', icon_argb, sizeof icon_argb);
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int sni_get(sd_bus *b, const char *path, const char *iface,
                   const char *prop, sd_bus_message *reply, void *ud,
                   sd_bus_error *err)
{
    if (!strcmp(prop, "Category"))
        return sd_bus_message_append(reply, "s", "ApplicationStatus");
    if (!strcmp(prop, "Id"))
        return sd_bus_message_append(reply, "s", "simple-osk");
    if (!strcmp(prop, "Title"))
        return sd_bus_message_append(reply, "s", "On-screen keyboard");
    if (!strcmp(prop, "Status"))
        return sd_bus_message_append(reply, "s", "Active");
    if (!strcmp(prop, "WindowId"))
        return sd_bus_message_append(reply, "u", 0);
    if (!strcmp(prop, "ItemIsMenu"))
        return sd_bus_message_append(reply, "b", 0);
    if (!strcmp(prop, "Menu"))
        return sd_bus_message_append(reply, "o", "/MenuBar");
    if (!strcmp(prop, "IconPixmap"))
        return append_pixmaps(reply);
    if (!strcmp(prop, "ToolTip")) {
        int r = sd_bus_message_open_container(reply, 'r', "sa(iiay)ss");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "s", "");
        if (r < 0) return r;
        r = sd_bus_message_open_container(reply, 'a', "(iiay)");
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "ss", "On-screen keyboard",
                                  "Click to show or hide");
        if (r < 0) return r;
        return sd_bus_message_close_container(reply);
    }
    /* IconName, OverlayIconName, AttentionIconName, AttentionMovieName,
     * IconThemePath: all empty, the pixmap above is used instead. */
    return sd_bus_message_append(reply, "s", "");
}

static int on_activate(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    toggle_keyboard(); /* left click */
    return sd_bus_reply_method_return(m, NULL);
}
static int on_quit(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    running = 0; /* middle click */
    return sd_bus_reply_method_return(m, NULL);
}
static int on_nothing(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    return sd_bus_reply_method_return(m, NULL);
}

/* ---------- About window ---------- */
/* A plain xdg-shell window, drawn like the keyboard: no GUI toolkit. */

#define ABOUT_W 420
#define ABOUT_H 240

static struct xdg_surface *about_xdg;
static struct xdg_toplevel *about_top;
static struct zxdg_toplevel_decoration_v1 *about_deco;
static int about_w = ABOUT_W, about_h = ABOUT_H;

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial)
{
    xdg_wm_base_pong(b, serial); /* proves we are not stuck */
}
static const struct xdg_wm_base_listener wm_base_listener = { wm_ping };

static void about_button(double *x, double *y, double *w, double *h)
{
    *w = 100;
    *h = 34;
    *x = (about_w - *w) / 2;
    *y = about_h - *h - 18;
}

static void close_about(void)
{
    if (!about_surface) return;
    if (ptr_surface == about_surface) ptr_surface = NULL;
    if (about_deco) zxdg_toplevel_decoration_v1_destroy(about_deco);
    xdg_toplevel_destroy(about_top);
    xdg_surface_destroy(about_xdg);
    wl_surface_destroy(about_surface);
    about_deco = NULL;
    about_top = NULL;
    about_xdg = NULL;
    about_surface = NULL;
}

static void about_click(double x, double y)
{
    double bx, by, bw, bh;
    about_button(&bx, &by, &bw, &bh);
    if (x >= bx && x < bx + bw && y >= by && y < by + bh) close_about();
}

static void draw_about(void)
{
    if (!about_surface) return;
    int stride = about_w * 4, size = stride * about_h;
    int fd = memfd_create("osk-about", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) < 0) { perror("shm"); return; }
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) { perror("mmap"); close(fd); return; }

    cairo_surface_t *cs = cairo_image_surface_create_for_data(
        mem, CAIRO_FORMAT_ARGB32, about_w, about_h, stride);
    cairo_t *cr = cairo_create(cs);
    cairo_set_source_rgb(cr, 0.12, 0.12, 0.14);
    cairo_paint(cr);

    double cx = about_w / 2.0, cy = about_h / 2.0;
    cairo_set_source_rgb(cr, 1, 1, 1);
    text_at(cr, "wayland-osk", cx, cy - 70, 26, 1);
    text_at(cr, "A small on-screen keyboard for Wayland.", cx, cy - 22, 15, 1);
    text_at(cr, "Public domain (The Unlicense).", cx, cy + 6, 15, 1);
    text_at(cr, "Mostly written with the help of an AI assistant.", cx,
            cy + 34, 15, 1);

    double bx, by, bw, bh;
    about_button(&bx, &by, &bw, &bh);
    cairo_set_source_rgb(cr, 0.22, 0.32, 0.55);
    cairo_rectangle(cr, bx, by, bw, bh);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    text_at(cr, "Close", bx + bw / 2, by + bh / 2, 15, 1);
    cairo_destroy(cr);
    cairo_surface_destroy(cs);

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, about_w, about_h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buf, &buffer_listener, NULL);
    wl_shm_pool_destroy(pool);
    munmap(mem, size);
    close(fd);

    wl_surface_attach(about_surface, buf, 0, 0);
    wl_surface_damage(about_surface, 0, 0, about_w, about_h);
    wl_surface_commit(about_surface);
}

static void about_xdg_configure(void *d, struct xdg_surface *xs,
                                uint32_t serial)
{
    xdg_surface_ack_configure(xs, serial);
    draw_about();
}
static const struct xdg_surface_listener about_xdg_listener = {
    about_xdg_configure,
};

static void about_top_configure(void *d, struct xdg_toplevel *t, int32_t w,
                                int32_t h, struct wl_array *states)
{
    if (w > 0 && h > 0) { /* a tiling compositor may pick the size */
        about_w = w;
        about_h = h;
    }
}
static void about_top_close(void *d, struct xdg_toplevel *t)
{
    close_about(); /* the title bar's close button */
}
static const struct xdg_toplevel_listener about_top_listener = {
    .configure = about_top_configure, .close = about_top_close,
};

static void show_about(void)
{
    if (about_surface) return; /* already open */
    if (!wm_base) { show_about_notification(); return; }
    about_w = ABOUT_W;
    about_h = ABOUT_H;
    about_surface = wl_compositor_create_surface(compositor);
    about_xdg = xdg_wm_base_get_xdg_surface(wm_base, about_surface);
    xdg_surface_add_listener(about_xdg, &about_xdg_listener, NULL);
    about_top = xdg_surface_get_toplevel(about_xdg);
    xdg_toplevel_add_listener(about_top, &about_top_listener, NULL);
    xdg_toplevel_set_title(about_top, "About wayland-osk");
    xdg_toplevel_set_app_id(about_top, "wayland-osk");
    xdg_toplevel_set_min_size(about_top, ABOUT_W, ABOUT_H);
    xdg_toplevel_set_max_size(about_top, ABOUT_W, ABOUT_H); /* fixed size */
    if (deco_manager) { /* ask for a normal title bar */
        about_deco = zxdg_decoration_manager_v1_get_toplevel_decoration(
            deco_manager, about_top);
        zxdg_toplevel_decoration_v1_set_mode(about_deco,
            ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    wl_surface_commit(about_surface); /* drawn on the first configure */
}

/* ---------- tray menu (com.canonical.dbusmenu) ---------- */
/* Right-clicking the tray icon asks the app for this menu and draws it
 * itself. Items: About, separator, Quit. */

enum { MENU_ROOT, MENU_ABOUT, MENU_SEP, MENU_QUIT, MENU_N };

static const struct { const char *label, *icon; } menu_items[MENU_N] = {
    [MENU_ABOUT] = { "About", "help-about" },
    [MENU_QUIT]  = { "Quit", "application-exit" },
};

/* Fallback when the compositor has no xdg-shell: a notification. */
static void show_about_notification(void)
{
    if (!bus) return;
    sd_bus_message *m = NULL;
    if (sd_bus_message_new_method_call(bus, &m, "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
            "Notify") < 0)
        return;
    sd_bus_message_append(m, "susss", "wayland-osk", 0u, "input-keyboard",
        "wayland-osk",
        "A small on-screen keyboard for Wayland.\n"
        "Public domain (The Unlicense).\n"
        "Mostly written with the help of an AI assistant.");
    sd_bus_message_open_container(m, 'a', "s");
    sd_bus_message_close_container(m);
    sd_bus_message_open_container(m, 'a', "{sv}");
    sd_bus_message_close_container(m);
    sd_bus_message_append(m, "i", 10000);
    sd_bus_call_async(bus, NULL, m, NULL, NULL, 0);
    sd_bus_message_unref(m);
}

static void menu_clicked(int id)
{
    if (id == MENU_ABOUT) show_about();
    else if (id == MENU_QUIT) running = 0; /* the main loop ends, the
                                              process exits */
}

static int append_menu_props(sd_bus_message *m, int id)
{
    int r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r < 0) return r;
    if (id == MENU_ROOT) {
        r = sd_bus_message_append(m, "{sv}", "children-display", "s", "submenu");
    } else if (id == MENU_SEP) {
        r = sd_bus_message_append(m, "{sv}", "type", "s", "separator");
    } else {
        r = sd_bus_message_append(m, "{sv}", "label", "s", menu_items[id].label);
        if (r >= 0)
            r = sd_bus_message_append(m, "{sv}", "icon-name", "s",
                                      menu_items[id].icon);
    }
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

/* One menu node: (id, properties, children). Only the root has children. */
static int append_menu_item(sd_bus_message *m, int id, int with_children)
{
    int r = sd_bus_message_open_container(m, 'r', "ia{sv}av");
    if (r < 0) return r;
    if ((r = sd_bus_message_append(m, "i", id)) < 0) return r;
    if ((r = append_menu_props(m, id)) < 0) return r;
    if ((r = sd_bus_message_open_container(m, 'a', "v")) < 0) return r;
    if (with_children)
        for (int c = 1; c < MENU_N; c++) {
            if ((r = sd_bus_message_open_container(m, 'v', "(ia{sv}av)")) < 0)
                return r;
            if ((r = append_menu_item(m, c, 0)) < 0) return r;
            if ((r = sd_bus_message_close_container(m)) < 0) return r;
        }
    if ((r = sd_bus_message_close_container(m)) < 0) return r;
    return sd_bus_message_close_container(m);
}

static int menu_get_layout(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    int32_t parent, depth;
    if (sd_bus_message_read(m, "ii", &parent, &depth) < 0 ||
        parent < 0 || parent >= MENU_N)
        return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_INVALID_ARGS,
                                          "no such menu item");
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "u", 1);
    if (r >= 0) r = append_menu_item(reply, parent, parent == MENU_ROOT);
    if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int menu_get_group_properties(sd_bus_message *m, void *ud,
                                     sd_bus_error *err)
{
    int ids[MENU_N], n = 0;
    int32_t id;
    if (sd_bus_message_enter_container(m, 'a', "i") >= 0) {
        while (n < MENU_N && sd_bus_message_read(m, "i", &id) > 0)
            if (id >= 0 && id < MENU_N) ids[n++] = id;
    }
    if (n == 0) /* empty list means all items */
        for (; n < MENU_N; n++) ids[n] = n;

    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "(ia{sv})");
    for (int i = 0; r >= 0 && i < n; i++) {
        if ((r = sd_bus_message_open_container(reply, 'r', "ia{sv}")) < 0) break;
        if ((r = sd_bus_message_append(reply, "i", ids[i])) < 0) break;
        if ((r = append_menu_props(reply, ids[i])) < 0) break;
        r = sd_bus_message_close_container(reply);
    }
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int menu_event(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    int32_t id;
    const char *event;
    if (sd_bus_message_read(m, "is", &id, &event) >= 0 &&
        !strcmp(event, "clicked"))
        menu_clicked(id);
    return sd_bus_reply_method_return(m, NULL);
}

static int menu_event_group(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    if (sd_bus_message_enter_container(m, 'a', "(isvu)") >= 0) {
        int32_t id;
        const char *event;
        while (sd_bus_message_enter_container(m, 'r', "isvu") > 0) {
            if (sd_bus_message_read(m, "is", &id, &event) >= 0 &&
                !strcmp(event, "clicked"))
                menu_clicked(id);
            sd_bus_message_skip(m, "vu");
            sd_bus_message_exit_container(m);
        }
    }
    return sd_bus_reply_method_return(m, "ai", 0);
}

static int menu_about_to_show(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    return sd_bus_reply_method_return(m, "b", 0);
}

static int menu_about_to_show_group(sd_bus_message *m, void *ud,
                                    sd_bus_error *err)
{
    return sd_bus_reply_method_return(m, "aiai", 0, 0);
}

static int menu_get_property(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_UNKNOWN_PROPERTY,
                                      "not supported");
}

static int menu_prop_get(sd_bus *b, const char *path, const char *iface,
                         const char *prop, sd_bus_message *reply, void *ud,
                         sd_bus_error *err)
{
    if (!strcmp(prop, "Version"))
        return sd_bus_message_append(reply, "u", 3);
    if (!strcmp(prop, "TextDirection"))
        return sd_bus_message_append(reply, "s", "ltr");
    if (!strcmp(prop, "Status"))
        return sd_bus_message_append(reply, "s", "normal");
    return sd_bus_message_append(reply, "as", 0); /* IconThemePath */
}

#define MPROP(name, sig) \
    SD_BUS_PROPERTY(name, sig, menu_prop_get, 0, SD_BUS_VTABLE_PROPERTY_CONST)
static const sd_bus_vtable menu_vtable[] = {
    SD_BUS_VTABLE_START(0),
    MPROP("Version", "u"), MPROP("TextDirection", "s"), MPROP("Status", "s"),
    MPROP("IconThemePath", "as"),
    SD_BUS_METHOD("GetLayout", "iias", "u(ia{sv}av)", menu_get_layout,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})",
                  menu_get_group_properties, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetProperty", "is", "v", menu_get_property,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Event", "isvu", "", menu_event,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("EventGroup", "a(isvu)", "ai", menu_event_group,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AboutToShow", "i", "b", menu_about_to_show,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AboutToShowGroup", "ai", "aiai", menu_about_to_show_group,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("ItemsPropertiesUpdated", "a(ia{sv})a(ias)", 0),
    SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
    SD_BUS_SIGNAL("ItemActivationRequested", "iu", 0),
    SD_BUS_VTABLE_END
};

#define PROP(name, sig) \
    SD_BUS_PROPERTY(name, sig, sni_get, 0, SD_BUS_VTABLE_PROPERTY_CONST)
static const sd_bus_vtable sni_vtable[] = {
    SD_BUS_VTABLE_START(0),
    PROP("Category", "s"), PROP("Id", "s"), PROP("Title", "s"),
    PROP("Status", "s"), PROP("WindowId", "u"), PROP("IconName", "s"),
    PROP("IconPixmap", "a(iiay)"), PROP("OverlayIconName", "s"),
    PROP("AttentionIconName", "s"), PROP("AttentionMovieName", "s"),
    PROP("ToolTip", "(sa(iiay)ss)"), PROP("ItemIsMenu", "b"),
    PROP("Menu", "o"), PROP("IconThemePath", "s"),
    SD_BUS_METHOD("Activate", "ii", "", on_activate,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SecondaryActivate", "ii", "", on_quit,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ContextMenu", "ii", "", on_nothing,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Scroll", "is", "", on_nothing,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

/* ---------- keyboard layout from Plasma ---------- */
/* Plasma's keyboard daemon (org.kde.keyboard) knows the active layout and
 * announces switches. The layout list, with variants and options, is read
 * from its config file, since the D-Bus list has only the names. */

static int reload_layouts;

static void csv_field(const char *s, int idx, char *out, size_t n)
{
    out[0] = 0;
    while (idx-- > 0) {
        s = strchr(s, ',');
        if (!s) return;
        s++;
    }
    size_t len = strcspn(s, ",");
    if (len >= n) len = n - 1;
    memcpy(out, s, len);
    out[len] = 0;
}

static int load_kxkbrc(void)
{
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char path[512];
    if (xdg && *xdg) snprintf(path, sizeof path, "%s/kxkbrc", xdg);
    else if (home) snprintf(path, sizeof path, "%s/.config/kxkbrc", home);
    else return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    char line[600], list[400] = "", var[400] = "";
    int in = 0, use = 1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') { in = !strcmp(line, "[Layout]"); continue; }
        if (!in) continue;
        if (!strncmp(line, "LayoutList=", 11)) snprintf(list, sizeof list, "%s", line + 11);
        else if (!strncmp(line, "VariantList=", 12)) snprintf(var, sizeof var, "%s", line + 12);
        else if (!strncmp(line, "Options=", 8)) snprintf(kb_options, sizeof kb_options, "%s", line + 8);
        else if (!strncmp(line, "Model=", 6)) snprintf(kb_model, sizeof kb_model, "%s", line + 6);
        else if (!strcmp(line, "Use=false")) use = 0;
    }
    fclose(f);
    if (!use || !list[0]) return 0;

    int n = 1;
    for (const char *p = list; *p; p++) n += *p == ',';
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        csv_field(list, i, layouts[i].name, sizeof layouts[i].name);
        csv_field(var, i, layouts[i].variant, sizeof layouts[i].variant);
    }
    nlayouts = n;
    return n;
}

static void load_layouts(void)
{
    int from_file = load_kxkbrc();
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    uint32_t idx;

    if (bus && sd_bus_call_method(bus, "org.kde.keyboard", "/Layouts",
            "org.kde.KeyboardLayouts", "getLayout", &err, &reply, "") >= 0) {
        if (sd_bus_message_read(reply, "u", &idx) >= 0) cur_layout = idx;
    }
    sd_bus_message_unref(reply);
    reply = NULL;
    sd_bus_error_free(&err);

    /* Names from the daemon: used when there is no config file, or when
     * the file disagrees with the daemon about how many layouts exist. */
    if (bus && sd_bus_call_method(bus, "org.kde.keyboard", "/Layouts",
            "org.kde.KeyboardLayouts", "getLayoutsList", &err, &reply, "") >= 0) {
        struct layout names[16];
        int n = 0;
        if (sd_bus_message_enter_container(reply, 'a', "(sss)") >= 0) {
            const char *a, *b, *c;
            while (n < 16 && sd_bus_message_read(reply, "(sss)", &a, &b, &c) > 0) {
                snprintf(names[n].name, sizeof names[n].name, "%s", a);
                names[n].variant[0] = 0;
                n++;
            }
        }
        if (n > 0 && n != from_file) {
            memcpy(layouts, names, n * sizeof *names);
            nlayouts = n;
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);

    if (cur_layout >= nlayouts) cur_layout = 0;
    build_labels();
    draw();
}

static void next_layout(void)
{
    if (!bus || nlayouts < 2) return;
    /* Ask Plasma; the layoutChanged signal then updates the labels. */
    sd_bus_call_method_async(bus, NULL, "org.kde.keyboard", "/Layouts",
        "org.kde.KeyboardLayouts", "setLayout", NULL, NULL, "u",
        (uint32_t)((cur_layout + 1) % nlayouts));
}

static int on_layout_changed(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    uint32_t idx;
    if (sd_bus_message_read(m, "u", &idx) >= 0 && (int)idx < nlayouts) {
        cur_layout = idx;
        build_labels();
        draw();
    }
    return 0;
}

static int on_layouts_reload(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    reload_layouts = 1;
    return 0;
}

static char item_name[64];

static void register_with_watcher(void)
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(bus, "org.kde.StatusNotifierWatcher",
        "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem", &err, NULL, "s", item_name);
    tray_ok = r >= 0;
    if (!tray_ok)
        fprintf(stderr, "note: no system tray found (%s)\n",
                err.message ? err.message : strerror(-r));
    sd_bus_error_free(&err);
}

/* The tray may not exist yet at login, or may restart (plasmashell):
 * register again whenever its watcher service appears. */
static int on_name_owner(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    const char *name, *old, *new;
    if (sd_bus_message_read(m, "sss", &name, &old, &new) < 0) return 0;
    if (!strcmp(name, "org.kde.StatusNotifierWatcher")) {
        if (new[0]) register_with_watcher();
        else tray_ok = 0;
    } else if (!strcmp(name, "org.kde.keyboard") && new[0]) {
        reload_layouts = 1;
    }
    return 0;
}

static void tray_init(void)
{
    make_icon();
    if (sd_bus_open_user(&bus) < 0) {
        fputs("note: no D-Bus session, running without tray icon\n", stderr);
        bus = NULL;
        return;
    }
    snprintf(item_name, sizeof item_name, "org.kde.StatusNotifierItem-%d-1",
             (int)getpid());
    if (sd_bus_add_object_vtable(bus, NULL, "/StatusNotifierItem",
                                 "org.kde.StatusNotifierItem", sni_vtable,
                                 NULL) < 0 ||
        sd_bus_add_object_vtable(bus, NULL, "/MenuBar",
                                 "com.canonical.dbusmenu", menu_vtable,
                                 NULL) < 0 ||
        sd_bus_request_name(bus, item_name, 0) < 0) {
        fputs("note: cannot export tray icon\n", stderr);
        sd_bus_unref(bus);
        bus = NULL;
        return;
    }
    sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        on_name_owner, NULL);
    sd_bus_match_signal(bus, NULL, "org.kde.keyboard", NULL, NULL,
                        "layoutChanged", on_layout_changed, NULL);
    sd_bus_match_signal(bus, NULL, "org.kde.keyboard", NULL, NULL,
                        "layoutListChanged", on_layouts_reload, NULL);
    register_with_watcher();
}

/* One loop for both Wayland and D-Bus. Returns 0 on a fatal error. */
static int run_loop(struct wl_display *display)
{
    while (running) {
        while (wl_display_prepare_read(display) != 0)
            wl_display_dispatch_pending(display);
        if (wl_display_flush(display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(display);
            return 0;
        }

        struct pollfd fds[2] = {
            { wl_display_get_fd(display), POLLIN, 0 },
            { bus ? sd_bus_get_fd(bus) : -1, bus ? sd_bus_get_events(bus) : 0, 0 },
        };
        int timeout = -1;
        uint64_t t;
        if (bus && sd_bus_get_timeout(bus, &t) >= 0 && t != UINT64_MAX) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now = ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
            timeout = t > now ? (int)((t - now + 999) / 1000) : 0;
        }
        int n = poll(fds, 2, timeout);
        if (n < 0 && errno != EINTR) {
            wl_display_cancel_read(display);
            return 0;
        }

        if (n > 0 && (fds[0].revents & POLLIN)) {
            if (wl_display_read_events(display) < 0) return 0;
        } else {
            wl_display_cancel_read(display);
        }
        if (n > 0 && (fds[0].revents & (POLLERR | POLLHUP))) return 0;
        if (wl_display_dispatch_pending(display) < 0) return 0;
        while (bus && sd_bus_process(bus, NULL) > 0)
            ;
        if (reload_layouts) {
            reload_layouts = 0;
            load_layouts();
        }
    }
    return 1;
}

static void global_add(void *d, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
#define BIND(var, type) \
    if (!strcmp(iface, type.name)) var = wl_registry_bind(reg, name, &type, 1)
    BIND(compositor, wl_compositor_interface);
    BIND(shm, wl_shm_interface);
    BIND(seat, wl_seat_interface);
    BIND(layer_shell, zwlr_layer_shell_v1_interface);
    BIND(relative_manager, zwp_relative_pointer_manager_v1_interface);
    BIND(shape_manager, wp_cursor_shape_manager_v1_interface);
    BIND(wm_base, xdg_wm_base_interface);
    BIND(deco_manager, zxdg_decoration_manager_v1_interface);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {
    global_add, global_remove,
};

static void on_signal(int sig)
{
    running = 0;
}

int main(void)
{
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) { fputs("no Wayland display\n", stderr); return 1; }

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (wm_base) xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);

    if (!compositor || !shm || !seat || !layer_shell ||
        !relative_manager) {
        fputs("compositor lacks layer-shell or relative-pointer\n", stderr);
        return 1;
    }
    if (!shape_manager)
        fputs("note: no cursor-shape support, cursor left unchanged\n",
              stderr);
    wl_seat_add_listener(seat, &seat_listener, NULL);

    uinput_init();
    tray_init();
    load_layouts();

    surface = wl_compositor_create_surface(compositor);
    layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "osk");
    /* Start anchored to all edges with size 0 to learn the screen size.
     * Keyboard focus is off by default, which is what lets the typed keys
     * reach the other application. */
    zwlr_layer_surface_v1_set_size(layer_surface, 0, 0);
    zwlr_layer_surface_v1_set_anchor(layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_add_listener(layer_surface, &layer_listener, NULL);
    wl_surface_commit(surface);

    /* Ctrl+C or kill must not leave a locked modifier held down. */
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    run_loop(display);
    close_about();
    release_modifiers(1);
    /* Closing the bus connection removes the tray icon at once. */
    if (bus) sd_bus_flush_close_unref(bus);
    ioctl(uinput_fd, UI_DEV_DESTROY);

    wl_display_disconnect(display);
    return 0;
}
