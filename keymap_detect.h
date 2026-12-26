/* keymap_detect.h — suggest a joypad -> keyboard keymap from a Godot game's own
   input actions. #included by main.c inside the per-game controls section (it
   uses the pack/zip readers and km_* tables defined there).

   A Godot game's input map lives in res://project.binary ("ECFG"): one entry per
   setting, "input/<action>" = { "deadzone": float, "events": [InputEvent...] }
   (Godot 3.0: the bare array), Variant-encoded (core/io/marshalls.cpp). We decode
   just enough of that to list each action's keys, and whether it already has a
   joypad or mouse binding, for both Godot 3 and 4 (different Variant type ids).
   Then kmd_suggest() assigns Switch buttons from the action names and keys
   ("jump" / Space -> A, "pause" / Escape -> +, arrows or WASD -> D-pad + stick). */

#define KMD_MAX_ACTIONS 128
#define KMD_MAX_KEYS    6

typedef struct {
    char name[48];
    int  keys[KMD_MAX_KEYS];   /* normalised key codes, see kmd_norm_key() */
    int  nkeys;
    int  joy;                  /* joypad button/axis events */
    int  mouse;                /* mouse button events */
} kmd_action;

typedef struct {
    int        ok;             /* project.binary found and parsed */
    int        count;
    kmd_action a[KMD_MAX_ACTIONS];
} kmd_info;

/* ---- Variant reader ------------------------------------------------------ */

typedef struct {
    const uint8_t *p;
    size_t len, off;
    int g4;                    /* Godot 4 type ids */
    int err;
} kmd_rd;

static uint32_t kmd_u32(kmd_rd *r) {
    if (r->err || r->off + 4 > r->len) { r->err = 1; return 0; }
    uint32_t v = rd32(r->p + r->off);
    r->off += 4;
    return v;
}

static void kmd_skip(kmd_rd *r, size_t n) {
    if (r->err || r->off + n > r->len) { r->err = 1; return; }
    r->off += n;
}

/* Variant string: u32 length, bytes, padded to 4. */
static void kmd_str(kmd_rd *r, char *out, size_t osz) {
    uint32_t n = kmd_u32(r);
    if (r->err || r->off + n > r->len) { r->err = 1; if (osz) out[0] = 0; return; }
    if (osz) {
        size_t c = n < osz - 1 ? n : osz - 1;
        memcpy(out, r->p + r->off, c);
        out[c] = 0;
    }
    r->off += (n + 3u) & ~3u;
}

/* Type ids that differ between the engines. */
#define KMD_T_STRING 4
static int kmd_t_object(const kmd_rd *r) { return r->g4 ? 24 : 17; }
static int kmd_t_dict(const kmd_rd *r)   { return r->g4 ? 27 : 18; }
static int kmd_t_array(const kmd_rd *r)  { return r->g4 ? 28 : 19; }

static void kmd_skip_body(kmd_rd *r, uint32_t hdr, int depth);

static void kmd_skip_var(kmd_rd *r, int depth) {
    uint32_t h = kmd_u32(r);
    kmd_skip_body(r, h, depth);
}

/* Godot 4.4+ typed containers carry the element type after the header. */
static void kmd_container_type(kmd_rd *r, uint32_t kind) {
    if (kind == 1) kmd_u32(r);                     /* builtin type id */
    else if (kind == 2 || kind == 3) kmd_str(r, NULL, 0); /* class name / script path */
}

static void kmd_skip_body(kmd_rd *r, uint32_t h, int depth) {
    if (r->err) return;
    if (depth > 32) { r->err = 1; return; }
    const int t = (int)(h & 0xFF);
    const int f64 = (h >> 16) & 1;               /* 64-bit int/float/real_t */
    const size_t rs = f64 ? 8 : 4;
    if (t == 0) return;                          /* nil */
    if (t == 1) { kmd_skip(r, 4); return; }      /* bool */
    if (t == 2 || t == 3) { kmd_skip(r, f64 ? 8 : 4); return; }
    if (t == KMD_T_STRING) { kmd_str(r, NULL, 0); return; }

    if (r->g4) {
        switch (t) {
            case 5:  kmd_skip(r, 2 * rs); return;   /* Vector2 */
            case 6:  kmd_skip(r, 8); return;        /* Vector2i */
            case 7:  kmd_skip(r, 4 * rs); return;   /* Rect2 */
            case 8:  kmd_skip(r, 16); return;       /* Rect2i */
            case 9:  kmd_skip(r, 3 * rs); return;   /* Vector3 */
            case 10: kmd_skip(r, 12); return;       /* Vector3i */
            case 11: kmd_skip(r, 6 * rs); return;   /* Transform2D */
            case 12: kmd_skip(r, 4 * rs); return;   /* Vector4 */
            case 13: kmd_skip(r, 16); return;       /* Vector4i */
            case 14: kmd_skip(r, 4 * rs); return;   /* Plane */
            case 15: kmd_skip(r, 4 * rs); return;   /* Quaternion */
            case 16: kmd_skip(r, 6 * rs); return;   /* AABB */
            case 17: kmd_skip(r, 9 * rs); return;   /* Basis */
            case 18: kmd_skip(r, 12 * rs); return;  /* Transform3D */
            case 19: kmd_skip(r, 16 * rs); return;  /* Projection */
            case 20: kmd_skip(r, 16); return;       /* Color */
            case 21: kmd_str(r, NULL, 0); return;   /* StringName */
            case 23: kmd_skip(r, 8); return;        /* RID */
            case 25: return;                        /* Callable (encoded empty) */
            case 26: kmd_str(r, NULL, 0); kmd_skip(r, 8); return; /* Signal */
            default: break;
        }
    } else {
        switch (t) {
            case 5:  kmd_skip(r, 2 * rs); return;   /* Vector2 */
            case 6:  kmd_skip(r, 4 * rs); return;   /* Rect2 */
            case 7:  kmd_skip(r, 3 * rs); return;   /* Vector3 */
            case 8:  kmd_skip(r, 6 * rs); return;   /* Transform2D */
            case 9:  kmd_skip(r, 4 * rs); return;   /* Plane */
            case 10: kmd_skip(r, 4 * rs); return;   /* Quat */
            case 11: kmd_skip(r, 6 * rs); return;   /* AABB */
            case 12: kmd_skip(r, 9 * rs); return;   /* Basis */
            case 13: kmd_skip(r, 12 * rs); return;  /* Transform */
            case 14: kmd_skip(r, 16); return;       /* Color */
            case 16: return;                        /* RID (encoded empty) */
            default: break;
        }
    }

    const int t_np = r->g4 ? 22 : 15;
    if (t == t_np) {                               /* NodePath */
        uint32_t n = kmd_u32(r);
        if (n & 0x80000000u) {
            uint32_t sub = kmd_u32(r);
            kmd_u32(r);                            /* flags */
            uint32_t total = (n & 0x7FFFFFFFu) + sub;
            for (uint32_t i = 0; i < total && !r->err; i++) kmd_str(r, NULL, 0);
        } else {
            r->off -= 4;
            kmd_str(r, NULL, 0);                   /* old format: plain string */
        }
        return;
    }
    if (t == kmd_t_object(r)) {
        if (h & (1u << 16)) { kmd_skip(r, 8); return; }   /* object as id */
        char cls[64];
        kmd_str(r, cls, sizeof cls);
        if (!cls[0]) return;                       /* null object */
        uint32_t n = kmd_u32(r);
        for (uint32_t i = 0; i < n && !r->err; i++) {
            kmd_str(r, NULL, 0);
            kmd_skip_var(r, depth + 1);
        }
        return;
    }
    if (t == kmd_t_dict(r)) {
        if (r->g4) {
            kmd_container_type(r, (h >> 16) & 3);
            kmd_container_type(r, (h >> 18) & 3);
        }
        uint32_t n = kmd_u32(r) & 0x7FFFFFFFu;
        for (uint32_t i = 0; i < n && !r->err; i++) {
            kmd_skip_var(r, depth + 1);
            kmd_skip_var(r, depth + 1);
        }
        return;
    }
    if (t == kmd_t_array(r)) {
        if (r->g4) kmd_container_type(r, (h >> 16) & 3);
        uint32_t n = kmd_u32(r) & 0x7FFFFFFFu;
        for (uint32_t i = 0; i < n && !r->err; i++) kmd_skip_var(r, depth + 1);
        return;
    }

    /* Packed arrays: u32 count, then elements (byte arrays padded to 4). */
    uint32_t n = kmd_u32(r);
    if (r->err) return;
    if (r->g4) {
        switch (t) {
            case 29: kmd_skip(r, (n + 3u) & ~3u); return;  /* bytes */
            case 30: kmd_skip(r, (size_t)n * 4); return;   /* int32 */
            case 31: kmd_skip(r, (size_t)n * 8); return;   /* int64 */
            case 32: kmd_skip(r, (size_t)n * 4); return;   /* float32 */
            case 33: kmd_skip(r, (size_t)n * 8); return;   /* float64 */
            case 34: for (uint32_t i = 0; i < n && !r->err; i++) kmd_str(r, NULL, 0); return;
            case 35: kmd_skip(r, (size_t)n * 2 * rs); return; /* Vector2 */
            case 36: kmd_skip(r, (size_t)n * 3 * rs); return; /* Vector3 */
            case 37: kmd_skip(r, (size_t)n * 16); return;  /* Color */
            case 38: kmd_skip(r, (size_t)n * 4 * rs); return; /* Vector4 */
            default: break;
        }
    } else {
        switch (t) {
            case 20: kmd_skip(r, (n + 3u) & ~3u); return;  /* bytes */
            case 21: kmd_skip(r, (size_t)n * 4); return;   /* int */
            case 22: kmd_skip(r, (size_t)n * 4); return;   /* real */
            case 23: for (uint32_t i = 0; i < n && !r->err; i++) kmd_str(r, NULL, 0); return;
            case 24: kmd_skip(r, (size_t)n * 8); return;   /* Vector2 */
            case 25: kmd_skip(r, (size_t)n * 12); return;  /* Vector3 */
            case 26: kmd_skip(r, (size_t)n * 16); return;  /* Color */
            default: break;
        }
    }
    r->err = 1;                                    /* unknown type */
}

/* Integer value of a bool/int/float variant; anything else is skipped -> 0. */
static int64_t kmd_scalar(kmd_rd *r) {
    uint32_t h = kmd_u32(r);
    if (r->err) return 0;
    const int t = (int)(h & 0xFF), f64 = (h >> 16) & 1;
    if (t == 1 || (t == 2 && !f64)) { uint32_t v = kmd_u32(r); return (int32_t)v; }
    if (t == 2 && f64) { uint32_t lo = kmd_u32(r), hi = kmd_u32(r); return (int64_t)(((uint64_t)hi << 32) | lo); }
    if (t == 3 && !f64) { uint32_t v = kmd_u32(r); float fv; memcpy(&fv, &v, 4); return (int64_t)fv; }
    if (t == 3 && f64) { uint32_t lo = kmd_u32(r), hi = kmd_u32(r); uint64_t v = ((uint64_t)hi << 32) | lo; double d; memcpy(&d, &v, 8); return (int64_t)d; }
    kmd_skip_body(r, h, 1);
    return 0;
}

/* Godot key code -> engine-neutral code: special keys (Godot 3 SPKEY 1<<24,
   Godot 4 SPECIAL 1<<22) become 0x10000 | their low byte, which is the same
   numbering in both engines; printable keys stay ASCII (letters upper case). */
static int kmd_norm_key(int64_t code) {
    if (code <= 0) return 0;
    if (code & (1 << 24)) return 0x10000 | (int)(code & 0xFF);
    if (code & (1 << 22)) return 0x10000 | (int)(code & 0xFF);
    if (code >= 'a' && code <= 'z') return (int)(code - 32);
    return (int)(code & 0xFFFFF);
}

/* Normalised code -> key name both engines accept (find_keycode, case-insensitive). */
static const char *kmd_key_name(int code) {
    static char buf[8];
    if (code & 0x10000) {
        int s = code & 0xFF;
        switch (s) {
            case 0x01: return "Escape";   case 0x02: return "Tab";      case 0x04: return "Backspace";
            case 0x05: return "Enter";    case 0x06: return "Kp Enter"; case 0x07: return "Insert";
            case 0x08: return "Delete";   case 0x0D: return "Home";     case 0x0E: return "End";
            case 0x0F: return "Left";     case 0x10: return "Up";       case 0x11: return "Right";
            case 0x12: return "Down";     case 0x13: return "PageUp";   case 0x14: return "PageDown";
            case 0x15: return "Shift";    case 0x16: return "Ctrl";     case 0x18: return "Alt";
            default: break;
        }
        if (s >= 0x1C && s <= 0x27) { snprintf(buf, sizeof buf, "F%d", s - 0x1C + 1); return buf; }
        return NULL;
    }
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) {
        buf[0] = (char)code; buf[1] = 0; return buf;
    }
    switch (code) {
        case ' ': return "Space";      case '-': return "Minus";      case '=': return "Equal";
        case ',': return "Comma";      case '.': return "Period";     case '/': return "Slash";
        case ';': return "Semicolon";  case '\'': return "Apostrophe"; case '[': return "BracketLeft";
        case ']': return "BracketRight"; case '\\': return "BackSlash"; case '`': return "QuoteLeft";
        default: return NULL;
    }
}

/* One InputEvent object (header already read): record keys / joypad / mouse. */
static void kmd_event(kmd_rd *r, uint32_t h, kmd_action *a) {
    if (h & (1u << 16)) { kmd_skip(r, 8); return; }
    char cls[48];
    kmd_str(r, cls, sizeof cls);
    if (!cls[0]) return;
    uint32_t n = kmd_u32(r);
    int64_t keycode = 0, physical = 0, label = 0;
    for (uint32_t i = 0; i < n && !r->err; i++) {
        char prop[40];
        kmd_str(r, prop, sizeof prop);
        if (!strcmp(prop, "keycode") || !strcmp(prop, "scancode")) keycode = kmd_scalar(r);
        else if (!strcmp(prop, "physical_keycode") || !strcmp(prop, "physical_scancode")) physical = kmd_scalar(r);
        else if (!strcmp(prop, "key_label")) label = kmd_scalar(r);
        else kmd_skip_var(r, 2);
    }
    if (r->err) return;
    if (!strcmp(cls, "InputEventKey")) {
        int k = kmd_norm_key(keycode ? keycode : physical ? physical : label);
        if (k && kmd_key_name(k) && a->nkeys < KMD_MAX_KEYS) {
            for (int i = 0; i < a->nkeys; i++) if (a->keys[i] == k) return;
            a->keys[a->nkeys++] = k;
        }
    } else if (!strncmp(cls, "InputEventJoypad", 16)) {
        a->joy++;
    } else if (!strcmp(cls, "InputEventMouseButton")) {
        a->mouse++;
    }
}

static void kmd_events_array(kmd_rd *r, uint32_t h, kmd_action *a) {
    if (r->g4) kmd_container_type(r, (h >> 16) & 3);
    uint32_t n = kmd_u32(r) & 0x7FFFFFFFu;
    for (uint32_t i = 0; i < n && !r->err; i++) {
        uint32_t eh = kmd_u32(r);
        if ((int)(eh & 0xFF) == kmd_t_object(r)) kmd_event(r, eh, a);
        else kmd_skip_body(r, eh, 2);
    }
}

/* Value of "input/<action>". */
static void kmd_action_value(kmd_rd *r, kmd_action *a) {
    uint32_t h = kmd_u32(r);
    const int t = (int)(h & 0xFF);
    if (t == kmd_t_array(r)) { kmd_events_array(r, h, a); return; }   /* Godot 3.0 */
    if (t != kmd_t_dict(r)) { kmd_skip_body(r, h, 0); return; }
    if (r->g4) { kmd_container_type(r, (h >> 16) & 3); kmd_container_type(r, (h >> 18) & 3); }
    uint32_t n = kmd_u32(r) & 0x7FFFFFFFu;
    for (uint32_t i = 0; i < n && !r->err; i++) {
        uint32_t kh = kmd_u32(r);
        char key[32] = "";
        if ((kh & 0xFF) == KMD_T_STRING || (r->g4 && (kh & 0xFF) == 21)) kmd_str(r, key, sizeof key);
        else kmd_skip_body(r, kh, 1);
        uint32_t vh = kmd_u32(r);
        if (!strcmp(key, "events") && (int)(vh & 0xFF) == kmd_t_array(r)) kmd_events_array(r, vh, a);
        else kmd_skip_body(r, vh, 1);
    }
}

static void kmd_parse_project(const uint8_t *p, size_t len, int g4, kmd_info *out) {
    if (len < 8 || memcmp(p, "ECFG", 4) != 0) return;
    uint32_t count = rd32(p + 4);
    size_t off = 8;
    for (uint32_t i = 0; i < count; i++) {
        if (off + 4 > len) return;
        uint32_t kl = rd32(p + off); off += 4;          /* setting names are NOT padded */
        if (off + kl + 4 > len) return;
        const char *name = (const char *)p + off;
        off += kl;
        uint32_t vl = rd32(p + off); off += 4;
        if (off + vl > len) return;
        if (kl > 6 && !strncmp(name, "input/", 6) && out->count < KMD_MAX_ACTIONS) {
            kmd_action *a = &out->a[out->count];
            memset(a, 0, sizeof *a);
            size_t nl = kl - 6 < sizeof a->name - 1 ? kl - 6 : sizeof a->name - 1;
            memcpy(a->name, name + 6, nl);
            a->name[nl] = 0;
            kmd_rd r = { p + off, vl, 0, g4, 0 };
            kmd_action_value(&r, a);
            if (!r.err) out->count++;
        }
        off += vl;
    }
    out->ok = 1;
}

typedef struct { uint64_t ofs, size; int found; } kmd_pck_probe;

static int kmd_pck_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    kmd_pck_probe *p = (kmd_pck_probe *)ctx;
    if (!strcmp(pck_strip_res(name), "project.binary") && !(flags & (GPCK_FILE_REMOVAL | GPCK_FILE_ENCRYPTED))) {
        p->ofs = ofs; p->size = size; p->found = 1;
        return 1;
    }
    return 0;
}

/* The game's project.binary (free it), or NULL (e.g. encrypted). */
static uint8_t *kmd_read_project(const char *path, size_t *r_len) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (ends_with_ci(path, ".apk") || ends_with_ci(path, ".zip")) {
        zipf z;
        if (zip_open(&z, path)) {
            zentry *e = zip_find(&z, "assets/project.binary");
            if (e) buf = (uint8_t *)zip_extract(&z, e, &len);
            zip_close(&z);
        }
    } else {
        kmd_pck_probe probe = { 0, 0, 0 };
        if (godot_pck_walk(path, kmd_pck_cb, &probe, NULL) && probe.found &&
            probe.size > 8 && probe.size < 16u * 1024u * 1024u) {
            FILE *f = fopen(path, "rb");
            if (f) {
                buf = (uint8_t *)malloc(probe.size);
                if (buf && fseek(f, (long)probe.ofs, SEEK_SET) == 0 && fread(buf, 1, probe.size, f) == probe.size) {
                    len = probe.size;
                } else {
                    free(buf); buf = NULL;
                }
                fclose(f);
            }
        }
    }
    *r_len = buf ? len : 0;
    return buf;
}

/* Read the game's input actions. Returns out->ok. */
static int kmd_detect(const char *path, int godot_major, kmd_info *out) {
    memset(out, 0, sizeof *out);
    size_t len = 0;
    uint8_t *buf = kmd_read_project(path, &len);
    if (buf) {
        kmd_parse_project(buf, len, godot_major >= 4, out);
        free(buf);
    }
    printf("[picker] %s: %s, %d input action(s)\n", path,
           out->ok ? "project.binary read" : "no readable project.binary", out->count);
    return out->ok;
}

/* ---- Suggestion ---------------------------------------------------------- */

/* km_input_names indices. */
enum { KMI_A, KMI_B, KMI_X, KMI_Y, KMI_L, KMI_R, KMI_ZL, KMI_ZR, KMI_PLUS, KMI_MINUS,
       KMI_UP, KMI_DOWN, KMI_LEFT, KMI_RIGHT, KMI_LSTICK, KMI_RSTICK,
       KMI_LS_UP, KMI_LS_DOWN, KMI_LS_LEFT, KMI_LS_RIGHT,
       KMI_RS_UP, KMI_RS_DOWN, KMI_RS_LEFT, KMI_RS_RIGHT };

static int kmd_contains_ci(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (const char *h = hay; *h; h++)
        if (!strncasecmp(h, needle, n)) return 1;
    return 0;
}

/* Is this action one we should map? (keyboard-only, not editor/debug noise) */
static int kmd_wanted(const kmd_action *a) {
    if (a->nkeys == 0 || a->joy) return 0;
    if (!strncmp(a->name, "ui_", 3)) {
        /* Godot's built-in UI actions: only the ones menus need. */
        static const char *const keep[] = { "ui_accept", "ui_select", "ui_cancel",
                                            "ui_up", "ui_down", "ui_left", "ui_right" };
        for (size_t i = 0; i < sizeof keep / sizeof *keep; i++)
            if (!strcmp(a->name, keep[i])) return 1;
        return 0;
    }
    static const char *const noise[] = { "test", "debug", "editor", "cheat", "dev_", "screenshot", "fullscreen",
                                         "fps", "minimize", "volume", "console" };
    for (size_t i = 0; i < sizeof noise / sizeof *noise; i++)
        if (kmd_contains_ci(a->name, noise[i])) return 0;
    return 1;
}

/* Name keywords per button; earlier buttons win ties. */
typedef struct { int input; const char *words[12]; } kmd_role;
static const kmd_role kmd_roles[] = {
    { KMI_A,     { "jump", "accept", "confirm", "submit", "ok", "select", "continue", "advance", "next", NULL } },
    { KMI_X,     { "interact", "use", "action", "talk", "pick", "grab", "activate", "examine", "inspect", "open", NULL } },
    { KMI_Y,     { "attack", "shoot", "fire", "hit", "punch", "swing", "throw", "cast", "special", NULL } },
    { KMI_B,     { "cancel", "back", "crouch", "dodge", "roll", "duck", "skip", NULL } },
    { KMI_R,     { "dash", "sprint", "run", "boost", "shift", NULL } },
    { KMI_L,     { "block", "shield", "guard", "walk", "focus", NULL } },
    { KMI_ZR,    { "shoot", "fire", "reload", NULL } },
    { KMI_ZL,    { "aim", "zoom", "target", "lock", NULL } },
    { KMI_PLUS,  { "pause", "menu", "escape", "quit", "exit", "options", "settings", "start", NULL } },
    { KMI_MINUS, { "inventory", "map", "journal", "info", "help", "restart", "reset", "retry", "tab", NULL } },
};

/* Key hints: which button a key usually lives on. */
static int kmd_key_hint(int code) {
    switch (code) {
        case ' ': case 0x10005: case 'Z': return KMI_A;    /* Space, Enter, Z */
        case 0x10001: return KMI_PLUS;                     /* Escape */
        case 0x10004: case 'C': return KMI_B;              /* Backspace */
        case 'E': case 'F': return KMI_X;
        case 'X': return KMI_Y;
        case 0x10015: return KMI_R;                        /* Shift */
        case 0x10016: return KMI_ZR;                       /* Ctrl */
        case 0x10002: return KMI_MINUS;                    /* Tab */
        case 'Q': return KMI_L;
        default: return -1;
    }
}

static int kmd_has_key(const kmd_action *a, int code) {
    for (int i = 0; i < a->nkeys; i++) if (a->keys[i] == code) return 1;
    return 0;
}

/* Fill keys[KM_INPUTS] (key names, "None" = unmapped). Returns how many inputs
   were mapped; r_mouse_only = wanted actions only reachable with the mouse. */
static int kmd_suggest(const kmd_info *info, char keys[][KM_KEYLEN], int *r_mouse_only, int *r_joypad) {
    int mapped = 0, mouse_only = 0, on_joy = 0;
    for (int i = 0; i < KM_INPUTS; i++) snprintf(keys[i], KM_KEYLEN, "None");

    int want[KMD_MAX_ACTIONS];
    for (int i = 0; i < info->count; i++) {
        const kmd_action *a = &info->a[i];
        want[i] = kmd_wanted(a);
        if (a->joy && strncmp(a->name, "ui_", 3)) on_joy++;
        if (!a->nkeys && a->mouse && !a->joy) mouse_only++;
    }

    /* Directions: arrows vs WASD, whichever covers more actions on the D-pad +
       left stick, the other on the right stick. */
    static const int arrows[4] = { 0x10010, 0x10012, 0x1000F, 0x10011 };   /* up down left right */
    static const int wasd[4]   = { 'W', 'S', 'A', 'D' };
    int n_arrows = 0, n_wasd = 0;
    for (int i = 0; i < info->count; i++) {
        if (!want[i]) continue;
        for (int d = 0; d < 4; d++) {
            if (kmd_has_key(&info->a[i], arrows[d])) { n_arrows++; break; }
        }
        int w = 0;
        for (int d = 0; d < 4; d++) w += kmd_has_key(&info->a[i], wasd[d]);
        if (w) n_wasd++;
    }
    /* WASD letters also show up as plain buttons; only treat them as movement
       if at least three of them are used. */
    int wasd_keys = 0;
    for (int d = 0; d < 4; d++)
        for (int i = 0; i < info->count; i++)
            if (want[i] && kmd_has_key(&info->a[i], wasd[d])) { wasd_keys++; break; }
    if (wasd_keys < 3) n_wasd = 0;

    const int *primary = NULL, *secondary = NULL;
    if (n_arrows >= n_wasd && n_arrows) { primary = arrows; secondary = n_wasd ? wasd : NULL; }
    else if (n_wasd) { primary = wasd; secondary = n_arrows ? arrows : NULL; }
    const int *dir_other = secondary;   /* direction keys either way, even if not on the right stick */
    if (secondary) {
        /* Only worth the right stick if some action uses the second set alone
           (Move_W = W + Up needs just one of them). */
        int needed = 0;
        for (int i = 0; i < info->count && !needed; i++) {
            if (!want[i]) continue;
            int has_p = 0, has_s = 0;
            for (int d = 0; d < 4; d++) {
                has_p |= kmd_has_key(&info->a[i], primary[d]);
                has_s |= kmd_has_key(&info->a[i], secondary[d]);
            }
            needed = has_s && !has_p;
        }
        if (!needed) secondary = NULL;
    }
    for (int d = 0; d < 4; d++) {
        if (primary) {
            const char *k = kmd_key_name(primary[d]);
            snprintf(keys[KMI_UP + d], KM_KEYLEN, "%s", k);
            snprintf(keys[KMI_LS_UP + d], KM_KEYLEN, "%s", k);
            mapped += 2;
        }
        if (secondary) {
            snprintf(keys[KMI_RS_UP + d], KM_KEYLEN, "%s", kmd_key_name(secondary[d]));
            mapped++;
        }
    }

    /* The key each remaining action would be pressed with: its first key that
       isn't already a direction. */
    int act_key[KMD_MAX_ACTIONS];
    for (int i = 0; i < info->count; i++) {
        act_key[i] = 0;
        if (!want[i]) continue;
        for (int k = 0; k < info->a[i].nkeys && !act_key[i]; k++) {
            int c = info->a[i].keys[k], is_dir = 0;
            for (int d = 0; d < 4; d++)
                if ((primary && c == primary[d]) || (dir_other && c == dir_other[d])) is_dir = 1;
            if (!is_dir) act_key[i] = c;
        }
    }

    /* Greedy: best (action, button) scores first. */
    int used_input[KM_INPUTS] = { 0 };
    for (int d = 0; d < 4; d++) {
        used_input[KMI_UP + d] = used_input[KMI_LS_UP + d] = primary != NULL;
        used_input[KMI_RS_UP + d] = secondary != NULL;
    }
    int done[KMD_MAX_ACTIONS] = { 0 };
    for (;;) {
        int best = 0, bi = -1, bb = -1;
        for (int i = 0; i < info->count; i++) {
            if (!act_key[i] || done[i]) continue;
            for (size_t r = 0; r < sizeof kmd_roles / sizeof *kmd_roles; r++) {
                int in = kmd_roles[r].input;
                if (used_input[in]) continue;
                int s = 0;
                for (int w = 0; kmd_roles[r].words[w]; w++)
                    if (kmd_contains_ci(info->a[i].name, kmd_roles[r].words[w])) { s = 10; break; }
                if (kmd_key_hint(act_key[i]) == in) s += 4;
                s = s * 16 - (int)r;               /* earlier roles win ties */
                if (s > best) { best = s; bi = i; bb = in; }
            }
        }
        if (bi < 0) break;
        done[bi] = 1;
        /* Several actions can share one key (ui_accept + jump on Space): map it once. */
        const char *k = kmd_key_name(act_key[bi]);
        int dup = 0;
        for (int j = 0; j < KM_INPUTS; j++) if (!strcasecmp(keys[j], k)) dup = 1;
        if (dup) continue;
        snprintf(keys[bb], KM_KEYLEN, "%s", k);
        used_input[bb] = 1;
        mapped++;
    }

    /* Leftovers onto whatever buttons are still free. */
    static const int spare[] = { KMI_A, KMI_B, KMI_X, KMI_Y, KMI_R, KMI_L, KMI_ZR, KMI_ZL,
                                 KMI_PLUS, KMI_MINUS, KMI_RSTICK, KMI_LSTICK };
    for (int rank = 0; rank < 3; rank++)
    for (int i = 0; i < info->count; i++) {
        if (!act_key[i] || done[i]) continue;
        const int c = act_key[i];
        const int key_rank = (c >= '0' && c <= '9') ? 1 : ((c & 0x10000) && (c & 0xFF) >= 0x1C) ? 2 : 0;
        if (key_rank != rank) continue;   /* number keys, then F-keys, go last */
        const char *k = kmd_key_name(c);
        int dup = 0;
        for (int j = 0; j < KM_INPUTS; j++) if (!strcasecmp(keys[j], k)) dup = 1;
        if (dup) continue;
        for (size_t s = 0; s < sizeof spare / sizeof *spare; s++) {
            if (used_input[spare[s]]) continue;
            snprintf(keys[spare[s]], KM_KEYLEN, "%s", k);
            used_input[spare[s]] = 1;
            mapped++;
            break;
        }
    }

    /* A is the button everyone tries first: if it's still free, give it Space or
       Enter from wherever they landed. */
    if (!used_input[KMI_A]) {
        static const char *const prefer[] = { "Space", "Enter" };
        for (int pi = 0; pi < 2 && !used_input[KMI_A]; pi++) {
            for (int j = 0; j < KMI_UP; j++) {
                if (j != KMI_A && !strcasecmp(keys[j], prefer[pi])) {
                    memcpy(keys[KMI_A], keys[j], KM_KEYLEN);
                    snprintf(keys[j], KM_KEYLEN, "None");
                    used_input[KMI_A] = 1;
                    break;
                }
            }
        }
    }

    if (r_mouse_only) *r_mouse_only = mouse_only;
    if (r_joypad) *r_joypad = on_joy;
    return mapped;
}

/* Comma list of the game's actions a key name triggers (for the controls screen). */
static void kmd_actions_for_key(const kmd_info *info, const char *key, char *out, size_t osz) {
    out[0] = 0;
    if (!info || !info->ok || !strcasecmp(key, "None")) return;
    size_t used = 0;
    for (int i = 0; i < info->count; i++) {
        const kmd_action *a = &info->a[i];
        for (int k = 0; k < a->nkeys; k++) {
            const char *n = kmd_key_name(a->keys[k]);
            if (n && !strcasecmp(n, key)) {
                int w = snprintf(out + used, osz - used, "%s%s", used ? ", " : "", a->name);
                if (w < 0 || (size_t)w >= osz - used) { if (osz > 4) strcpy(out + osz - 4, "..."); return; }
                used += (size_t)w;
                break;
            }
        }
    }
}
