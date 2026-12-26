/* delete_game.h -- holding A (or a finger) on a game: delete it, and its saves if wanted.

   Where the saves are:
   - Godot: worked out from the game's own project settings, by the same rules as the
     engines' get_user_data_dir() (os_switch.cpp).
   - Ren'Py: only known once the game's scripts run, so the engine notes it down at every
     start: sdmc:/renpy/saves/.index/<game file>.txt (renpy.py, path_to_saves).
   A folder is only ever deleted if del_save_dir_ok() agrees. */

#define RENPY_SAVES "sdmc:/renpy/saves/"

/* ---- where the saves are ---- */

typedef struct { char name[256], custom[256]; int use_custom; } del_proj;

static void del_parse_project(const uint8_t *p, size_t len, int g4, del_proj *out) {
    memset(out, 0, sizeof *out);
    if (len < 8 || memcmp(p, "ECFG", 4) != 0) return;
    uint32_t count = rd32(p + 4);
    size_t off = 8;
    for (uint32_t i = 0; i < count; i++) {
        if (off + 4 > len) return;
        uint32_t kl = rd32(p + off); off += 4;
        if (kl > len || off + kl + 4 > len) return;
        const char *key = (const char *)p + off;
        off += kl;
        uint32_t vl = rd32(p + off); off += 4;
        if (vl > len || off + vl > len) return;
        kmd_rd r = { p + off, vl, 0, g4, 0 };
#define DEL_KEY(s) (kl == sizeof(s) - 1 && !memcmp(key, s, sizeof(s) - 1))
        if (DEL_KEY("application/config/name") || DEL_KEY("application/config/custom_user_dir_name")) {
            char *dst = DEL_KEY("application/config/name") ? out->name : out->custom;
            if ((kmd_u32(&r) & 0xFF) == KMD_T_STRING) kmd_str(&r, dst, sizeof out->name);
            if (r.err) dst[0] = 0;
        } else if (DEL_KEY("application/config/use_custom_user_dir")) {
            if ((kmd_u32(&r) & 0xFF) == 1) out->use_custom = kmd_u32(&r) != 0;
        }
#undef DEL_KEY
        off += vl;
    }
}

/* Godot's OS::get_safe_dir_name(). */
static void del_safe_name(const char *in, int allow_paths, char *out, size_t osz) {
    while (isspace((unsigned char)*in)) in++;
    size_t n = strlen(in), o = 0;
    while (n && isspace((unsigned char)in[n - 1])) n--;
    for (size_t i = 0; i < n && o + 1 < osz; i++) {
        char c = in[i];
        if (c == '\\') c = allow_paths ? '/' : '-';
        else if (c == '/' && !allow_paths) c = '-';
        else if (strchr(":*?\"<>|", c)) c = '-';
        if (allow_paths && c == '.' && i + 1 < n && in[i + 1] == '.') { c = '-'; i++; }
        out[o++] = c;
    }
    out[o] = 0;
}

/* The game's user:// folder on the SD card. */
static void del_godot_dir(const del_proj *pr, int major, char *out, size_t osz) {
    const char *data = major >= 4 ? "sdmc:/switch/godot4" : "sdmc:/switch";
    char name[256], custom[256];
    out[0] = 0;
    del_safe_name(pr->name, 0, name, sizeof name);
    if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) return;   /* shared by unnamed games */
    if (pr->use_custom) {
        del_safe_name(pr->custom, 1, custom, sizeof custom);
        snprintf(out, osz, "%s/%s", data, custom[0] ? custom : name);
    } else {
        snprintf(out, osz, "%s/godot/app_userdata/%s", data, name);
    }
}

/* Whether `dir` is one game's own save folder: below a known saves folder, or, for a
   Godot game with its own folder name, not one that belongs to an engine or homebrew. */
static int del_save_dir_ok(const char *dir) {
    static const char *const roots[] = { RENPY_SAVES, "sdmc:/switch/godot/app_userdata/", "sdmc:/switch/godot4/godot/app_userdata/" };
    size_t n = strlen(dir);
    if (n < 8 || n >= 500 || strstr(dir, "..") || strstr(dir, "//") || strchr(dir, '\\') || dir[n - 1] == '/' || strstr(dir, "/./") ||
        dir[n - 1] == '.') return 0;
    for (size_t i = 0; i < sizeof roots / sizeof *roots; i++) {
        size_t l = strlen(roots[i]);
        if (!strncmp(dir, roots[i], l)) return dir[l] && dir[l] != '.' && !strchr(dir + l, '/');
    }
    const char *rest = NULL;
    static const char *const own4[] = { "godot", "dotnet", "spec", "config", "cache", "shader_cache", "logs" };
    static const char *const own3[] = { "godot", "godot4", "engines", "renpy", "appstore", "exit_request" };
    const char *const *own = NULL;
    size_t own_n = 0;
    if (!strncmp(dir, "sdmc:/switch/godot4/", 20)) { rest = dir + 20; own = own4; own_n = sizeof own4 / sizeof *own4; }
    else if (!strncmp(dir, "sdmc:/switch/", 13)) { rest = dir + 13; own = own3; own_n = sizeof own3 / sizeof *own3; }
    if (!rest || !*rest || *rest == '.') return 0;
    size_t l = strcspn(rest, "/");
    for (size_t i = 0; i < own_n; i++)
        if (strlen(own[i]) == l && !strncasecmp(rest, own[i], l)) return 0;
    /* sdmc:/switch/<name> is also where other homebrew lives. */
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        int nro = 0;
        while ((de = readdir(d))) nro |= ends_with_ci(de->d_name, ".nro");
        closedir(d);
        if (nro) return 0;
    }
    return 1;
}

/* Fills `out` with the save folder, or "" if it isn't known. */
static void del_find_saves(const game_entry *g, char *out, size_t osz) {
    out[0] = 0;
    if (!strcmp(g->engine, "godot")) {
        size_t len = 0;
        uint8_t *buf = kmd_read_project(g->path, &len);
        if (!buf) return;
        del_proj pr;
        del_parse_project(buf, len, g->godot_major >= 4, &pr);
        free(buf);
        del_godot_dir(&pr, g->godot_major, out, osz);
    } else {
        const char *base = strrchr(g->path, '/');
        char idx[700];
        snprintf(idx, sizeof idx, RENPY_SAVES ".index/%s.txt", base ? base + 1 : g->path);
        FILE *f = fopen(idx, "r");
        if (f) {
            if (!fgets(out, (int)osz, f)) out[0] = 0;
            fclose(f);
            size_t n = strlen(out);
            while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == '/')) out[--n] = 0;
        }
    }
    if (!del_save_dir_ok(out)) out[0] = 0;
}

/* ---- deleting ---- */

/* Counts, or removes, everything below `dir` (and `dir` itself). */
static int del_tree(const char *dir, int do_remove, int depth, int *files, int64_t *bytes) {
    if (depth > 16) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int ok = 1, more = 1;
    while (more) {
        /* Removing while reading can skip entries: start over after each batch. */
        char batch[16][256];
        int n = 0;
        struct dirent *de;
        more = 0;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            if (do_remove && n == 16) { more = 1; break; }
            snprintf(batch[do_remove ? n++ : 0], sizeof batch[0], "%s", de->d_name);
            if (do_remove) continue;
            char p[900];
            struct stat st;
            snprintf(p, sizeof p, "%s/%s", dir, batch[0]);
            if (stat(p, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) del_tree(p, 0, depth + 1, files, bytes);
            else { (*files)++; *bytes += st.st_size; }
        }
        closedir(d);
        if (!do_remove) return 1;
        for (int i = 0; i < n; i++) {
            char p[900];
            struct stat st;
            snprintf(p, sizeof p, "%s/%s", dir, batch[i]);
            if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) ok &= del_tree(p, 1, depth + 1, files, bytes);
            else if (remove(p) != 0) ok = 0;
        }
        if (!ok) return 0;                    /* would only find the same files again */
        if (more && !(d = opendir(dir))) return 0;
    }
    return rmdir(dir) == 0;
}

/* The game file and what the picker and the engines keep next to it. */
static int del_game_files(const game_entry *g) {
    if (remove(g->path) != 0) return 0;
    static const char *const side[] = { ".settings", ".keymap", ".dksh", ".patch" };
    char p[700];
    for (size_t i = 0; i < sizeof side / sizeof *side; i++) {
        snprintf(p, sizeof p, "%s%s", g->path, side[i]);
        remove(p);
    }
    if (ends_with_ci(g->path, ".apk")) {      /* bake_game.sh's name for an APK's shaders */
        snprintf(p, sizeof p, "%.*s.pck.dksh", (int)(strlen(g->path) - 4), g->path);
        remove(p);
    }
    return 1;
}

/* ---- the dialog ---- */

/* 0: nothing was deleted, 1: the game is gone. `msg` gets something to show afterwards. */
static int delete_dialog(SDL_Renderer *ren, TTF_Font *big, TTF_Font *font, const game_entry *games, int count, int idx, char *msg, size_t msz) {
    SDL_Color white = { 235, 235, 235, 255 }, dim = { 150, 150, 150, 255 }, warn = { 255, 170, 90, 255 };
    const game_entry *g = &games[idx];
    char dir[600], shared[256] = "", info[200], title[340], fileline[400];
    int files = 0, have = 0, with_saves = 0, looked = 0;
    int64_t bytes = 0;
    msg[0] = 0;

    del_find_saves(g, dir, sizeof dir);
    if (dir[0]) {
        del_tree(dir, 0, 0, &files, &bytes);
        have = files > 0;
    }
    struct stat st;
    const char *base = strrchr(g->path, '/');
    snprintf(title, sizeof title, "Delete \"%.200s\"?", g->title);
    snprintf(fileline, sizeof fileline, "%.300s  (%.1f MB)", base ? base + 1 : g->path, stat(g->path, &st) == 0 ? st.st_size / 1048576.0 : 0.0);
    if (have) snprintf(info, sizeof info, "%d file%s, %.1f MB", files, files == 1 ? "" : "s", bytes / 1048576.0);
    else if (dir[0]) snprintf(info, sizeof info, "This game has no saves.");
    else if (!strcmp(g->engine, "renpy")) snprintf(info, sizeof info, "Not known yet: start the game once with the current Ren'Py engine.");
    else snprintf(info, sizeof info, "Couldn't work out where this game's saves are.");

    enum { ROW_SAVES, ROW_DELETE, ROW_CANCEL, ROWS };
    const SDL_Rect panel = { 190, 130, SCREEN_W - 380, 440 };
    const SDL_Rect row[ROWS] = {
        { panel.x + 40, panel.y + 160, panel.w - 80, 50 },
        { panel.x + 40, panel.y + 350, (panel.w - 100) / 2, 54 },
        { panel.x + 60 + (panel.w - 100) / 2, panel.y + 350, (panel.w - 100) / 2, 54 } };
    int sel = ROW_CANCEL, armed = 0;          /* armed: a finger went down on this dialog */
    for (;;) {
        SDL_Event ev;
        int act = -1;
        while (act < 0 && SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { SDL_PushEvent(&ev); return 0; }
            if (ev.type == SDL_FINGERDOWN) armed = 1;
            if (ev.type == SDL_FINGERUP && armed) {      /* not the release of the hold that got us here */
                SDL_Point p = { (int)(ev.tfinger.x * SCREEN_W), (int)(ev.tfinger.y * SCREEN_H) };
                for (int i = 0; i < ROWS; i++)
                    if (SDL_PointInRect(&p, &row[i])) { sel = i; act = i; }
            }
            if (ev.type != SDL_CONTROLLERBUTTONDOWN) continue;
            switch (ev.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_A: return 0;                          /* physical B */
                case SDL_CONTROLLER_BUTTON_B: act = sel; break;                  /* physical A */
                case SDL_CONTROLLER_BUTTON_DPAD_UP:    sel = ROW_SAVES; break;
                case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  if (sel == ROW_SAVES) sel = ROW_CANCEL; break;
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  if (sel == ROW_CANCEL) sel = ROW_DELETE; break;
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if (sel == ROW_DELETE) sel = ROW_CANCEL; break;
                default: break;
            }
        }
        if (act == ROW_CANCEL) return 0;
        if (act == ROW_SAVES && have) {
            with_saves = !with_saves;
            /* E.g. two versions of one game. Looked for once, when it matters: it opens
               every other game's file. */
            for (int i = 0; i < count && with_saves && !looked; i++) {
                char other[600];
                if (i == idx || strcmp(games[i].engine, g->engine)) continue;
                del_find_saves(&games[i], other, sizeof other);
                if (!strcasecmp(other, dir)) { snprintf(shared, sizeof shared, "%s", games[i].title); break; }
            }
            looked = 1;
        }
        if (act == ROW_DELETE) {
            if (!del_game_files(g)) {
                snprintf(msg, msz, "Couldn't delete the game. Nothing was removed.");
                picker_log("delete: couldn't remove %s", g->path);
                return 0;
            }
            picker_log("delete: removed %s", g->path);
            if (with_saves && del_save_dir_ok(dir)) {
                int ok = del_tree(dir, 1, 0, &files, &bytes);
                picker_log("delete: %s %s", ok ? "removed" : "COULDN'T fully remove", dir);
                if (!ok) snprintf(msg, msz, "The game was deleted, but not all of its saves.");
            }
            if (!strcmp(g->engine, "renpy")) {
                char idxf[700];
                snprintf(idxf, sizeof idxf, RENPY_SAVES ".index/%s.txt", base ? base + 1 : g->path);
                if (with_saves || !have) remove(idxf);
            }
            return 1;
        }

        SDL_SetRenderDrawColor(ren, 12, 13, 17, 255);
        SDL_RenderClear(ren);
        SDL_SetRenderDrawColor(ren, 28, 31, 40, 255);
        SDL_RenderFillRect(ren, &panel);
        draw_text_centered(ren, big, title, SCREEN_W / 2, panel.y + 28, panel.w - 40, white);
        draw_text_centered(ren, font, fileline, SCREEN_W / 2, panel.y + 84, panel.w - 40, dim);

        if (sel == ROW_SAVES) {
            SDL_SetRenderDrawColor(ren, 44, 54, 78, 255);
            SDL_RenderFillRect(ren, &row[ROW_SAVES]);
        }
        SDL_Rect box = { row[0].x + 12, row[0].y + 11, 28, 28 };
        SDL_SetRenderDrawColor(ren, have ? 200 : 80, have ? 205 : 80, have ? 215 : 80, 255);
        SDL_RenderFillRect(ren, &box);
        SDL_Rect in = { box.x + 3, box.y + 3, 22, 22 };
        SDL_SetRenderDrawColor(ren, with_saves ? 70 : 28, with_saves ? 130 : 31, with_saves ? 220 : 40, 255);
        SDL_RenderFillRect(ren, &in);
        draw_text_left(ren, font, "Also delete its saves", box.x + 44, row[0].y + 12, have ? white : dim);
        draw_text_centered(ren, font, info, SCREEN_W / 2, panel.y + 224, panel.w - 40, dim);
        if (have) draw_text_centered(ren, font, dir, SCREEN_W / 2, panel.y + 254, panel.w - 40, dim);
        if (shared[0] && with_saves) {
            char line[340];
            snprintf(line, sizeof line, "\"%.120s\" uses the same saves.", shared);
            draw_text_centered(ren, font, line, SCREEN_W / 2, panel.y + 290, panel.w - 40, warn);
        }
        for (int i = ROW_DELETE; i <= ROW_CANCEL; i++) {
            if (i == ROW_DELETE) SDL_SetRenderDrawColor(ren, sel == i ? 205 : 105, sel == i ? 60 : 45, sel == i ? 55 : 45, 255);
            else SDL_SetRenderDrawColor(ren, sel == i ? 90 : 52, sel == i ? 150 : 57, sel == i ? 240 : 70, 255);
            SDL_RenderFillRect(ren, &row[i]);
            draw_text_centered(ren, font, i == ROW_CANCEL ? "Cancel" : with_saves ? "Delete game and saves" : "Delete game",
                               row[i].x + row[i].w / 2, row[i].y + 14, row[i].w - 10, white);
        }
        draw_text_centered(ren, font, "D-pad: Move   A: Select   B: Cancel", SCREEN_W / 2, SCREEN_H - 60, SCREEN_W - 80, dim);
        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }
}
