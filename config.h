/* -*- mode: c; -*- */

/*
 * tyler configuration, compiled in. Fleet rule: nothing machine-specific
 * lives here — no output names, no per-host paths. One binary, one
 * config, every machine.
 *
 * Colors are RGBA floats for wlr_scene; values carried over from
 * tyler-classic's palette.
 */

/* classic's palette: #444444 #222222 #BBBBBB #93a660 #4f5b3f #EEEEEE */
/* clang-format off */
static const float colors[][4] = {
        [COLOR_NORMAL_BORDER] = { 0.267f, 0.267f, 0.267f, 1.0f },
        [COLOR_NORMAL_BG]     = { 0.133f, 0.133f, 0.133f, 1.0f },
        [COLOR_NORMAL_FG]     = { 0.733f, 0.733f, 0.733f, 1.0f },
        [COLOR_SELECT_BORDER] = { 0.576f, 0.651f, 0.376f, 1.0f },
        [COLOR_SELECT_BG]     = { 0.310f, 0.357f, 0.247f, 1.0f },
        [COLOR_SELECT_FG]     = { 0.933f, 0.933f, 0.933f, 1.0f },
};
/* clang-format on */

static const int border_width = 2;
static const int gap          = 10; /* around every tile, edges included */

/* window corners, in pixels; 0 is square. The border follows them. */
static const int corner_radius = 16;

/*
 * A glow around the focused window in its border color, glow_size
 * pixels wide at glow_alpha of the color's strength; 0 is none. Keep
 * it under gap, or it reaches the neighboring tile.
 */
static const int glow_size    = 0;
static const float glow_alpha = 1.0f;

static const float master_ratio = 0.5f;

static const int showbar = 1;

/*
 * One string feeds the bar (and later the menu); the bar height derives
 * from it. The family is the fontconfig alias, not a font: naming one
 * here puts a taste in every install. Change it and rebuild if yours
 * differs.
 */
static const char *fontname = "monospace:size=28";

/*
 * The status feeder: spawned by the compositor, one line on stdout per
 * bar update. tyler-status -o is the stdout transport of classic's
 * feeder (~/.local/bin, found via PATH); if it is missing the spawn
 * fails quietly and the status field stays empty.
 */
static const char *const statuscmd[] = { "tyler-status", "-o", 0 };

/*
 * Keyboard autorepeat, applied to every keyboard the moment it appears
 * (new_input) — no xset, nothing to revert.
 */
static const int repeat_rate  = 60;  /* per second */
static const int repeat_delay = 250; /* ms */

/*
 * Pointer devices, applied the moment one appears (new_input) — the
 * 30-libinput-local.conf policy carried over from the X sessions:
 * natural scrolling everywhere; tap and acceleration are touchpad
 * concerns (mice keep libinput's stock flat-ish acceleration).
 */
static const int natural_scrolling = 1;
static const int tap_to_click      = 1;

static const enum libinput_config_accel_profile accel_profile =
        LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
static const double accel_speed = 0.5; /* [-1, 1] */

/*
 * The pointer. 0 is the system default theme, which is the machine's
 * business and not ours to have an opinion about. Name a theme here --
 * one libxcursor can find, under ~/.icons or /usr/share/icons -- and
 * tyler hands it to clients too, so the image does not change shape at
 * a window edge. Sizes are per theme; libxcursor rounds to the nearest
 * one shipped.
 */
static const char *cursor_theme = 0;
static const int cursor_size    = 24;

/*
 * The keyboard backlight. A key press lights it at kbd_backlight_level
 * percent of the LED's maximum and kbd_backlight_timeout ms after the
 * last press it goes out, the way macOS runs it. The LED is the
 * /sys/class/leds entry named exactly kbd_backlight, Apple's plain PWM
 * that nothing else drives, found at startup. A vendor-prefixed one
 * (dell::kbd_backlight) belongs to an EC that runs the level and the
 * idle timer by itself, and is left alone; so is a machine with none.
 * Level 0 turns the feature off, timeout 0 keeps it lit. The
 * XF86KbdBrightness keys, where a keyboard has them, move the level in
 * steps of kbd_backlight_step.
 */
static const int kbd_backlight_level   = 40;    /* percent */
static const int kbd_backlight_timeout = 15000; /* ms */
static const int kbd_backlight_step    = 10;    /* percent per key */

static const char *const termcmd[] = { "foot", 0 };

/*
 * Window swallowing: a mapped window whose process descends from a
 * terminal listed here replaces that terminal until the child closes.
 * Exempt app_ids never swallow (foot inside foot opens side by side).
 * Floating (fixed-size) children swallow only when swallow_floating is
 * non-zero; transient dialogs never do.
 */
static const char *const swallow_terminals[] = { "foot", 0 };
static const char *const swallow_exempt[]    = { "foot", 0 };
static const int swallow_floating            = 0;

/* the XF86 media rows: pactl and light, the tools this fleet has */
static const char *const volupcmd[] = {
        "pactl", "set-sink-volume", "@DEFAULT_SINK@", "+5%", 0
};
static const char *const voldowncmd[] = {
        "pactl", "set-sink-volume", "@DEFAULT_SINK@", "-5%", 0
};
static const char *const volmutecmd[] = {
        "pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle", 0
};
static const char *const brightupcmd[]   = { "light", "-A", "5", 0 };
static const char *const brightdowncmd[] = { "light", "-U", "5", 0 };

#define MODKEY   WLR_MODIFIER_ALT
#define MODSHIFT (MODKEY | WLR_MODIFIER_SHIFT)

#define TAGKEYS(key, shifted, n)                 \
        { MODKEY,   key,     view_tag,   n },    \
        { MODSHIFT, shifted, change_tag, n }

/* clang-format off */
static const struct key keys[] = {
        { MODKEY,   XKB_KEY_Return,  zoom,              0 },
        { MODSHIFT, XKB_KEY_Return,  spawn_terminal,    0 },
        { MODKEY,   XKB_KEY_p,       menu_open,         0 },
        { MODKEY,   XKB_KEY_b,       toggle_bar,        0 },
        { MODKEY,   XKB_KEY_j,       focus_next,        0 },
        { MODKEY,   XKB_KEY_k,       focus_prev,        0 },
        { MODKEY,   XKB_KEY_Tab,     focus_last,        0 },
        { MODSHIFT, XKB_KEY_Right,   focus_next,        0 },  /* classic */
        { MODSHIFT, XKB_KEY_Left,    focus_prev,        0 },  /* classic */
        { MODSHIFT, XKB_KEY_C,       zap,               0 },
        { MODKEY,   XKB_KEY_comma,   focus_prev_screen, 0 },
        { MODKEY,   XKB_KEY_period,  focus_next_screen, 0 },
        { MODSHIFT, XKB_KEY_less,    move_prev_screen,  0 },
        { MODSHIFT, XKB_KEY_greater, move_next_screen,  0 },
        { 0,        XKB_KEY_Print,   screenshot,        0 },
        { MODSHIFT, XKB_KEY_S,       screenshot,        0 },  /* no Print key */

        { 0, XKB_KEY_XF86AudioRaiseVolume,  volume_up,       0 },
        { 0, XKB_KEY_XF86AudioLowerVolume,  volume_down,     0 },
        { 0, XKB_KEY_XF86AudioMute,         volume_mute,     0 },
        { 0, XKB_KEY_XF86MonBrightnessUp,   brightness_up,   0 },
        { 0, XKB_KEY_XF86MonBrightnessDown, brightness_down, 0 },
        { 0, XKB_KEY_XF86KbdBrightnessUp,   kbd_backlight_up,   0 },
        { 0, XKB_KEY_XF86KbdBrightnessDown, kbd_backlight_down, 0 },

        { MODKEY,   XKB_KEY_t,       toggle_tiling,     0 },
        { MODKEY,   XKB_KEY_f,       toggle_fullscreen, 0 },
        { MODKEY,   XKB_KEY_m,       toggle_monocle,    0 },
        { MODSHIFT, XKB_KEY_Q,       quit,              0 },

        TAGKEYS(XKB_KEY_1, XKB_KEY_exclam,      1),
        TAGKEYS(XKB_KEY_2, XKB_KEY_at,          2),
        TAGKEYS(XKB_KEY_3, XKB_KEY_numbersign,  3),
        TAGKEYS(XKB_KEY_4, XKB_KEY_dollar,      4),
        TAGKEYS(XKB_KEY_5, XKB_KEY_percent,     5),
        TAGKEYS(XKB_KEY_6, XKB_KEY_asciicircum, 6),
        TAGKEYS(XKB_KEY_7, XKB_KEY_ampersand,   7),
        TAGKEYS(XKB_KEY_8, XKB_KEY_asterisk,    8),
        TAGKEYS(XKB_KEY_9, XKB_KEY_parenleft,   9),
};

static const struct button buttons[] = {
        { MODKEY, BTN_LEFT,  mouse_move   },
        { MODKEY, BTN_RIGHT, mouse_resize },
};
/* clang-format on */
