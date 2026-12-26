/* picker_config.h -- settings that apply to every game, and the order of the Games tab.

   Included by main.c. File: sdmc:/switch/game_picker.cfg ("name = value" lines). */

#define PICKER_CFG "sdmc:/switch/game_picker.cfg"

/* What the games can be ordered by. The first one chosen counts first: "engine, az" is
   the Godot 3 games A-Z, then the Godot 4 ones A-Z, then Ren'Py. */
enum { ORD_NONE = 0, ORD_ENGINE, ORD_AZ, ORD_ZA, ORD_COUNT };
static const char *const ord_names[ORD_COUNT]  = { "", "engine", "az", "za" };       /* in the file */
static const char *const ord_labels[ORD_COUNT] = { "", "Engine", "A-Z", "Z-A" };
#define ORD_MAX 2   /* A-Z and Z-A exclude each other */

typedef struct {
    int opengl;               /* Godot games use OpenGL instead of deko3d (holding L swaps) */
    int check_updates;        /* look for new versions when the picker starts */
    int order[ORD_MAX];       /* ORD_*, first = most significant; ORD_NONE ends it */
} picker_cfg;

static picker_cfg g_cfg = { 0, 1, { ORD_ENGINE, ORD_AZ } };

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
        if (!strcasecmp(name, "renderer")) g_cfg.opengl = !strcasecmp(value, "opengl");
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
    fprintf(f, "renderer = %s\n", g_cfg.opengl ? "opengl" : "deko3d");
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
