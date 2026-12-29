/* picker_config.h -- settings that apply to every game, and the order of the Games tab.

   Included by main.c. File: sdmc:/switch/game_picker.cfg ("name = value" lines). */

#define PICKER_CFG "sdmc:/switch/game_picker.cfg"

/* What the games can be ordered by. The first one chosen counts first: "engine, az" is
   the Godot 3 games A-Z, then the Godot 4 ones A-Z, then Ren'Py. */
enum { ORD_NONE = 0, ORD_ENGINE, ORD_AZ, ORD_ZA, ORD_COUNT };
static const char *const ord_names[ORD_COUNT]  = { "", "engine", "az", "za" };       /* in the file */
static const char *const ord_labels[ORD_COUNT] = { "", "Engine", "A-Z", "Z-A" };
#define ORD_MAX 2   /* A-Z and Z-A exclude each other */

/* "Renderer" choices. Default (only for a single game) = the one chosen in Settings. */
enum { RENDERER_DEFAULT, RENDERER_VULKAN, RENDERER_DEKO3D, RENDERER_OPENGL, RENDERER_COUNT };
static const char *const renderer_names[] = { "default", "vulkan", "deko3d", "opengl" };                    /* in the files */
static const char *const renderer_labels[] = { "Default", "Vulkan", "deko3d", "OpenGL" };

/* Does the installed Godot 4 engine have the Vulkan renderer? If so there is a vulkan.txt in
   its romfs, whose table of file names is read here. Looked up again when the file changes. */
static int godot4_has_vulkan(void) {
    static time_t s_time;
    static off_t s_size;
    static int s_has;
    struct stat st;
    if (stat(GODOT4_NRO, &st) != 0) return 0;
    if (st.st_mtime == s_time && st.st_size == s_size) return s_has;
    s_time = st.st_mtime; s_size = st.st_size; s_has = 0;

    FILE *f = fopen(GODOT4_NRO, "rb");
    if (!f) return 0;
    uint32_t nro_size = 0;
    uint64_t asset[2], hdr[10];   /* romfs offset and size;  romfs header */
    char magic[4];
    if (fseek(f, 0x18, SEEK_SET) == 0 && fread(&nro_size, 4, 1, f) == 1 &&
        fseek(f, (long)nro_size, SEEK_SET) == 0 && fread(magic, 1, 4, f) == 4 && !memcmp(magic, "ASET", 4) &&
        fseek(f, (long)nro_size + 0x28, SEEK_SET) == 0 && fread(asset, 8, 2, f) == 2 && asset[1] >= sizeof hdr &&
        fseek(f, (long)(nro_size + asset[0]), SEEK_SET) == 0 && fread(hdr, 8, 10, f) == 10 &&
        hdr[8] > 0 && hdr[8] < 1 << 20) {
        char *names = malloc(hdr[8]);
        if (names && fseek(f, (long)(nro_size + asset[0] + hdr[7]), SEEK_SET) == 0 && fread(names, 1, hdr[8], f) == hdr[8])
            for (uint64_t i = 0; i + 10 <= hdr[8] && !s_has; i++)
                s_has = !memcmp(names + i, "vulkan.txt", 10);
        free(names);
    }
    fclose(f);
    return s_has;
}

typedef struct {
    int renderer;             /* RENDERER_*, for Godot games; a game's own settings win over it. Games
                                 that can't use Vulkan (Godot 3) run on deko3d instead */
    int check_updates;        /* look for new versions when the picker starts */
    int order[ORD_MAX];       /* ORD_*, first = most significant; ORD_NONE ends it */
} picker_cfg;

static picker_cfg g_cfg = { RENDERER_VULKAN, 1, { ORD_ENGINE, ORD_AZ } };

static void cfg_parse_order(const char *v, int *order) {
    int n = 0;
    for (int i = 0; i < ORD_MAX; i++) order[i] = ORD_NONE;
    while (*v && n < ORD_MAX) {
        while (*v == ' ' || *v == ',') v++;
        size_t l = strcspn(v, " ,");
        for (int k = 1; k < ORD_COUNT && l; k++) {
            if (strlen(ord_names[k]) != l || strncasecmp(v, ord_names[k], l)) continue;
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (order[i] == k || (order[i] != ORD_ENGINE && k != ORD_ENGINE)) dup = 1;
            if (!dup) order[n++] = k;
        }
        v += l;
    }
}

static void cfg_load(void) {
    FILE *f = fopen(PICKER_CFG, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *name = km_trim(line), *value = km_trim(eq + 1);
        /* "renderer" is from before Vulkan: "deko3d" there was just the default. */
        if (!strcasecmp(name, "renderer")) { if (!strcasecmp(value, "opengl")) g_cfg.renderer = RENDERER_OPENGL; }
        else if (!strcasecmp(name, "godot_renderer")) {
            for (int i = RENDERER_DEFAULT + 1; i < RENDERER_COUNT; i++)
                if (!strcasecmp(value, renderer_names[i])) g_cfg.renderer = i;
        }
        else if (!strcasecmp(name, "check_updates")) g_cfg.check_updates = km_truthy(value);
        else if (!strcasecmp(name, "order")) cfg_parse_order(value, g_cfg.order);
    }
    fclose(f);
}

static void cfg_order_text(const int *order, int labels, char *out, size_t osz) {
    out[0] = 0;
    for (int i = 0; i < ORD_MAX && order[i]; i++) {
        size_t l = strlen(out);
        snprintf(out + l, osz - l, "%s%s", i ? ", " : "", (labels ? ord_labels : ord_names)[order[i]]);
    }
}

static int cfg_save(void) {
    char ord[64];
    cfg_order_text(g_cfg.order, 0, ord, sizeof ord);
    FILE *f = fopen(PICKER_CFG, "w");
    if (!f) { printf("[picker] can't write %s\n", PICKER_CFG); return 0; }
    fprintf(f, "# Game Picker settings (+ in the picker).\n");
    fprintf(f, "# godot_renderer = vulkan | deko3d | opengl, for games without a choice of their own\n");
    fprintf(f, "godot_renderer = %s\n", renderer_names[g_cfg.renderer]);
    fprintf(f, "check_updates = %s\n", g_cfg.check_updates ? "yes" : "no");
    fprintf(f, "# order = engine | az | za, most important first (empty: as found on the SD card)\n");
    fprintf(f, "order = %s\n", ord);
    return fclose(f) == 0;
}

/* Choosing a key adds it at the end; choosing it again takes it out. A-Z and Z-A replace
   each other in place. */
static void cfg_order_toggle(int *order, int key) {
    for (int i = 0; i < ORD_MAX; i++) {
        if (order[i] != key) continue;
        for (int j = i; j < ORD_MAX - 1; j++) order[j] = order[j + 1];
        order[ORD_MAX - 1] = ORD_NONE;
        return;
    }
    for (int i = 0; i < ORD_MAX; i++) {
        if (order[i] == ORD_NONE || (key != ORD_ENGINE && order[i] != ORD_ENGINE)) {
            order[i] = key;
            return;
        }
    }
}

static int cfg_order_pos(const int *order, int key) {   /* 1-based, 0 = not chosen */
    for (int i = 0; i < ORD_MAX; i++)
        if (order[i] == key) return i + 1;
    return 0;
}

/* Godot 3, Godot 4, Ren'Py. */
static int game_engine_rank(const game_entry *g) {
    if (strcmp(g->engine, "godot") != 0) return 9;
    return g->godot_major;
}

static int games_cmp(const void *pa, const void *pb) {
    const game_entry *a = (const game_entry *)pa, *b = (const game_entry *)pb;
    for (int i = 0; i < ORD_MAX && g_cfg.order[i]; i++) {
        int c = 0;
        switch (g_cfg.order[i]) {
            case ORD_ENGINE: c = game_engine_rank(a) - game_engine_rank(b); break;
            case ORD_AZ: c = strcasecmp(a->title, b->title); break;
            case ORD_ZA: c = strcasecmp(b->title, a->title); break;
        }
        if (c) return c;
    }
    return a->scan_index - b->scan_index;   /* as found (qsort isn't stable) */
}

/* Reorders games[]; returns the new index of the one that was at `sel`. */
static int games_sort(game_entry *games, int count, int sel) {
    char keep[600] = "";
    if (sel >= 0 && sel < count) snprintf(keep, sizeof keep, "%s", games[sel].path);
    if (count > 1) qsort(games, (size_t)count, sizeof *games, games_cmp);
    for (int i = 0; i < count; i++)
        if (!strcmp(games[i].path, keep)) return i;
    return 0;
}
