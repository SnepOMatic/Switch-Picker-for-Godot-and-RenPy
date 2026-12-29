/* settings_ui.h -- '+': the picker's settings. Engines to install or update at the top,
   then settings for every game, then the order of the Games tab. */

enum { SET_FIRST_ENGINE = 0, SET_RENDERER = UPD_COUNT, SET_CHECK, SET_ORD_ENGINE, SET_ORD_AZ, SET_ORD_ZA, SET_ROWS };

/* What the button of an engine row says. Returns 1 if it can be pressed. */
static int set_engine_button(int i, char *btn, size_t bsz, char *info, size_t isz) {
    SDL_LockMutex(g_upd.lock);
    upd_item it = g_upd.item[i];
    int busy = g_upd.running, checked = g_upd.checked, dl = g_upd.downloading, ok = g_upd.repo_ok[it.repo];
    int64_t now = g_upd.dl_now, total = g_upd.dl_total;
    SDL_UnlockMutex(g_upd.lock);

    if (!it.installed[0]) snprintf(info, isz, "Not installed");
    else if (!strcmp(it.installed, "?")) snprintf(info, isz, i == UPD_DOTNET ? "Copied by hand" : "Unknown version");
    else if (!it.installed_build) snprintf(info, isz, "%s (built on a PC)", it.installed);
    else snprintf(info, isz, "%s", it.installed);

    if (dl == i) {
        snprintf(btn, bsz, "%d%%", total > 0 ? (int)(now * 100 / total) : 0);
        return 0;
    }
    if (it.avail_build) {
        size_t l = strlen(info);
        if (!it.installed[0]) snprintf(info + l, isz - l, "  -  %s, %.0f MB", it.avail, it.size / 1048576.0);
        else if (it.installed_build != it.avail_build) snprintf(info + l, isz - l, "  ->  %s, %.0f MB", it.avail, it.size / 1048576.0);
        if (!it.installed[0]) snprintf(btn, bsz, "Install");
        /* Also for a build made on a PC, whose age isn't known. */
        else if (!it.installed_build || it.avail_build > it.installed_build) snprintf(btn, bsz, "Update");
        else { snprintf(btn, bsz, "Up to date"); return 0; }
        return !busy;
    }
    if (busy && dl < 0) snprintf(btn, bsz, "Checking...");
    else if (!checked) snprintf(btn, bsz, "Not checked");
    else snprintf(btn, bsz, "%s", ok ? "Not available" : "No release found");
    return 0;
}

static void set_draw_button(SDL_Renderer *ren, TTF_Font *font, const char *text, int right, int y, int enabled, int sel) {
    int w = 0, h = 0;
    TTF_SizeUTF8(font, text, &w, &h);
    int bw = w + 32 < 150 ? 150 : w + 32;
    SDL_Rect r = { right - bw, y - 4, bw, 34 };
    if (enabled) SDL_SetRenderDrawColor(ren, sel ? 90 : 50, sel ? 150 : 84, sel ? 240 : 140, 255);
    else SDL_SetRenderDrawColor(ren, 38, 41, 50, 255);
    SDL_RenderFillRect(ren, &r);
    draw_text_centered(ren, font, text, r.x + bw / 2, y, bw - 8,
                       enabled ? (SDL_Color){ 255, 255, 255, 255 } : (SDL_Color){ 125, 125, 125, 255 });
}

/* Returns 1 if the picker should restart into its new version, else 0. */
static int settings_ui(SDL_Renderer *ren, TTF_Font *big, TTF_Font *font) {
    SDL_Color white = { 235, 235, 235, 255 }, dim = { 150, 150, 150, 255 }, accent = { 120, 190, 255, 255 }, warn = { 255, 170, 90, 255 };
    int sel = 0, running = 1;
    picker_cfg before = g_cfg;
    static const int ord_of_row[SET_ROWS] = { [SET_ORD_ENGINE] = ORD_ENGINE, [SET_ORD_AZ] = ORD_AZ, [SET_ORD_ZA] = ORD_ZA };

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { SDL_PushEvent(&ev); running = 0; break; }
            if (ev.type != SDL_CONTROLLERBUTTONDOWN) continue;
            int b = ev.cbutton.button, act = 0;
            /* SDL uses positional names: physical B = _A, A = _B, Y = _X. */
            switch (b) {
                case SDL_CONTROLLER_BUTTON_A:
                case SDL_CONTROLLER_BUTTON_START: running = 0; break;
                case SDL_CONTROLLER_BUTTON_DPAD_UP:   sel = (sel + SET_ROWS - 1) % SET_ROWS; break;
                case SDL_CONTROLLER_BUTTON_DPAD_DOWN: sel = (sel + 1) % SET_ROWS; break;
                case SDL_CONTROLLER_BUTTON_X: upd_start(-1); break;                     /* Y: check now */
                case SDL_CONTROLLER_BUTTON_B: act = 1; break;
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: act = sel >= UPD_COUNT; break;   /* never starts a download */
                default: break;
            }
            if (!act) continue;
            if (sel < UPD_COUNT) {
                char btn[32], info[120];
                if (set_engine_button(sel, btn, sizeof btn, info, sizeof info)) upd_start(sel);
            } else if (sel == SET_RENDERER) {
                if (g_cfg.renderer == RENDERER_VULKAN && !godot4_has_vulkan()) g_cfg.renderer = RENDERER_DEKO3D;
                int step = b == SDL_CONTROLLER_BUTTON_DPAD_LEFT ? RENDERER_COUNT - 1 : 1;
                do g_cfg.renderer = (g_cfg.renderer + step) % RENDERER_COUNT;
                while (g_cfg.renderer == RENDERER_DEFAULT || (g_cfg.renderer == RENDERER_VULKAN && !godot4_has_vulkan()));
            }
            else if (sel == SET_CHECK) g_cfg.check_updates = !g_cfg.check_updates;
            else cfg_order_toggle(g_cfg.order, ord_of_row[sel]);
        }

        SDL_LockMutex(g_upd.lock);
        int restart = g_upd.self_ready, dl = g_upd.downloading;
        char err[160];
        snprintf(err, sizeof err, "%s", g_upd.error);
        SDL_UnlockMutex(g_upd.lock);
        if (restart) {
            if (memcmp(&before, &g_cfg, sizeof before)) cfg_save();
            return 1;
        }

        SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
        SDL_RenderClear(ren);
        draw_text_centered(ren, big, "Settings", SCREEN_W / 2, 14, SCREEN_W - 80, white);

        const int left = 110, right = SCREEN_W - 110, row_h = 42;
        int y = 70;
        for (int r = 0; r < SET_ROWS; r++) {
            if (r == 0 || r == SET_RENDERER || r == SET_ORD_ENGINE) {
                if (r) y += 14;
                draw_text_left(ren, font, r == 0 ? "Engines" : r == SET_RENDERER ? "All games" : "Order of the games", left - 20, y, accent);
                if (r == SET_ORD_ENGINE) {
                    char ord[64], line[120];
                    cfg_order_text(g_cfg.order, 1, ord, sizeof ord);
                    snprintf(line, sizeof line, "%s", ord[0] ? ord : "As found on the SD card");
                    draw_text_right(ren, font, line, right, y, white);
                }
                y += 34;
            }
            if (r == sel) {
                SDL_Rect hl = { left - 20, y - 7, right - left + 40, row_h - 2 };
                SDL_SetRenderDrawColor(ren, 34, 40, 56, 255);
                SDL_RenderFillRect(ren, &hl);
            }
            SDL_Color lc = r == sel ? white : dim;
            if (r < UPD_COUNT) {
                char btn[32], info[120];
                int en = set_engine_button(r, btn, sizeof btn, info, sizeof info);
                draw_text_left(ren, font, g_upd.item[r].name, left, y, lc);
                draw_text_left(ren, font, info, left + 220, y, dim);
                set_draw_button(ren, font, btn, right, y, en, r == sel);
            } else if (r == SET_RENDERER) {
                draw_text_left(ren, font, "3D renderer (Godot)", left, y, lc);
                char val[40];
                const int vk = g_cfg.renderer == RENDERER_VULKAN && godot4_has_vulkan();
                snprintf(val, sizeof val, "< %s >", renderer_labels[!vk && g_cfg.renderer == RENDERER_VULKAN ? RENDERER_DEKO3D : g_cfg.renderer]);
                draw_text_right(ren, font, val, right, y, accent);
                if (vk)
                    draw_text_left(ren, font, "Godot 3 games: deko3d", left + 300, y, dim);
            } else if (r == SET_CHECK) {
                draw_text_left(ren, font, "Check for updates at start", left, y, lc);
                draw_text_right(ren, font, g_cfg.check_updates ? "< Yes >" : "< No >", right, y, accent);
            } else {
                int pos = cfg_order_pos(g_cfg.order, ord_of_row[r]);
                char num[8] = "";
                if (pos) snprintf(num, sizeof num, "%d", pos);
                SDL_Rect box = { left, y - 1, 28, 28 };
                SDL_SetRenderDrawColor(ren, pos ? 60 : 44, pos ? 100 : 47, pos ? 165 : 58, 255);
                SDL_RenderFillRect(ren, &box);
                draw_text_centered(ren, font, num, box.x + 14, y, 28, white);
                draw_text_left(ren, font, ord_labels[ord_of_row[r]], left + 46, y, lc);
            }
            y += row_h;
        }
        if (err[0]) draw_text_centered(ren, font, err, SCREEN_W / 2, SCREEN_H - FOOTER_H - 34, SCREEN_W - 60, warn);
        else if (dl == UPD_PICKER) draw_text_centered(ren, font, "The picker restarts when this is done.", SCREEN_W / 2, SCREEN_H - FOOTER_H - 34, SCREEN_W - 60, dim);

        SDL_SetRenderDrawColor(ren, 14, 15, 20, 255);
        SDL_Rect botbar = { 0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H };
        SDL_RenderFillRect(ren, &botbar);
        draw_text_centered(ren, font, sel >= SET_ORD_ENGINE ? "A: Choose or remove (the first one chosen counts first)   Y: Check for updates   B: Back"
                                                             : "A: Select   Y: Check for updates   B: Back",
                           SCREEN_W / 2, SCREEN_H - FOOTER_H + 8, SCREEN_W - 40, dim);
        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }
    if (memcmp(&before, &g_cfg, sizeof before)) cfg_save();
    return 0;
}
