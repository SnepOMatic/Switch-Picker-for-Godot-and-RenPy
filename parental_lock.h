/* parental_lock.h -- PIN locks: the "Browse itch.io" tab and the hidden library.

   Included by main.c after itch_browse.h. Each lock has its own PIN and files.
   - itch.io: with a PIN set, the tab shows a lock screen and nothing contacts itch.io
     until the PIN is entered; leaving the tab locks it again. '-' on the (unlocked)
     tab sets, changes or removes the PIN.
   - hidden library (L3 + '-'): the PIN is asked for before switching to it; going back
     to the normal library locks it again. X inside it sets, changes or removes the PIN.

   sdmc:/switch/game_picker[_alt].lock        "v1 <salt> <hash>": the PIN is not stored.
   sdmc:/switch/game_picker[_alt].lock.tries  wrong PINs in a row; after PLOCK_FREE_TRIES
                                              each one costs a wait, also after a restart.

   A forgotten PIN: delete the .lock file from the SD card. So this keeps a child out, not
   someone who can edit the SD card. A damaged lock file counts as locked. */

#define PLOCK_MIN 4
#define PLOCK_MAX 8
#define PLOCK_FREE_TRIES 5
#define PLOCK_ROUNDS 20000

typedef struct {
    const char *file, *tries_file;
    const char *title;            /* menu heading */
    const char *locked_title;     /* lock screen heading */
    const char *ask;              /* keyboard heading */
    const char *is_set, *not_set; /* menu text */
    const char *forgot;
    const char *done_set, *done_removed;

    int loaded, set, valid;       /* set: a lock file exists; valid: it could be read */
    int unlocked;                 /* PIN entered on this visit */
    u8 salt[16], hash[32];
    int tries;
    u64 wait_until;               /* system tick */
    char msg[120];
} plock;

static plock g_lock_itch = {
    .file = "sdmc:/switch/game_picker.lock", .tries_file = "sdmc:/switch/game_picker.lock.tries",
    .title = "Parental lock for itch.io", .locked_title = "itch.io is locked", .ask = "Enter the PIN for itch.io",
    .is_set = "A PIN is set: it's needed to open the itch.io tab.",
    .not_set = "No PIN is set: anyone can browse and download from itch.io.",
    .forgot = "If you forget the PIN, delete /switch/game_picker.lock from the SD card.",
    .done_set = "PIN set. itch.io locks when you leave this tab.",
    .done_removed = "PIN removed. itch.io is open to everyone.",
};
/* What's shown before the PIN is entered doesn't say what it is for. */
static plock g_lock_alt = {
    .file = "sdmc:/switch/game_picker_alt.lock", .tries_file = "sdmc:/switch/game_picker_alt.lock.tries",
    .title = "Lock for the hidden library", .locked_title = "Locked", .ask = "Enter the PIN",
    .is_set = "A PIN is set: it's needed to open this library.",
    .not_set = "No PIN is set: L3 and - opens this library for anyone.",
    .forgot = "If you forget the PIN, delete /switch/game_picker_alt.lock from the SD card.",
    .done_set = "PIN set. This library locks when you leave it.",
    .done_removed = "PIN removed. This library is open to everyone.",
};

/* Back to "not loaded yet", keeping the texts. */
static void plock_reset(plock *p) {
    p->loaded = p->set = p->valid = p->unlocked = p->tries = 0;
    p->wait_until = 0;
    p->msg[0] = 0;
}

static void plock_hash(const char *pin, const u8 *salt, u8 *out) {
    u8 buf[32 + 16 + PLOCK_MAX];
    size_t n = strlen(pin);
    if (n > PLOCK_MAX) n = PLOCK_MAX;
    memset(buf, 0, sizeof buf);
    for (int i = 0; i < PLOCK_ROUNDS; i++) {      /* slows down guessing from the file */
        memcpy(buf + 32, salt, 16);
        memcpy(buf + 48, pin, n);
        sha256CalculateHash(out, buf, 48 + n);
        memcpy(buf, out, 32);
    }
}

static int plock_unhex(const char *s, u8 *out, int n) {
    for (int i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[i * 2]) || !isxdigit((unsigned char)s[i * 2 + 1])) return 0;
        if (sscanf(s + i * 2, "%2x", &v) != 1) return 0;
        out[i] = (u8)v;
    }
    return s[n * 2] == 0;
}

/* Seconds to wait after a wrong PIN: 30 s, then doubling, up to 15 minutes. */
static int plock_wait_secs(int tries) {
    if (tries < PLOCK_FREE_TRIES) return 0;
    int s = 30;
    for (int i = PLOCK_FREE_TRIES; i < tries && s < 900; i++) s *= 2;
    return s > 900 ? 900 : s;
}

static void plock_start_wait(plock *p) {
    int s = plock_wait_secs(p->tries);
    p->wait_until = s ? armGetSystemTick() + armNsToTicks((u64)s * 1000000000ULL) : 0;
}

static int plock_wait_left(plock *p) {
    u64 now = armGetSystemTick();
    if (now >= p->wait_until) return 0;
    return (int)(armTicksToNs(p->wait_until - now) / 1000000000ULL) + 1;
}

static void plock_save_tries(plock *p) {
    if (p->tries == 0) { remove(p->tries_file); return; }
    FILE *f = fopen(p->tries_file, "w");
    if (f) { fprintf(f, "%d\n", p->tries); fclose(f); }
}

static void plock_load(plock *p) {
    if (p->loaded) return;
    p->loaded = 1;
    struct stat st;
    if (stat(p->file, &st) != 0) return;       /* no PIN set */
    p->set = 1;
    char ver[8] = "", salt[40] = "", hash[72] = "";
    FILE *f = fopen(p->file, "r");
    if (f) {
        if (fscanf(f, "%7s %39s %71s", ver, salt, hash) == 3 && !strcmp(ver, "v1"))
            p->valid = plock_unhex(salt, p->salt, 16) && plock_unhex(hash, p->hash, 32);
        fclose(f);
    }
    f = fopen(p->tries_file, "r");
    if (f) {
        if (fscanf(f, "%d", &p->tries) != 1 || p->tries < 0) p->tries = PLOCK_FREE_TRIES;
        fclose(f);
        plock_start_wait(p);
    }
    if (!p->valid) picker_log("%s is damaged: it stays locked (delete it to reset)", p->file);
}

static int plock_locked(plock *p) {
    plock_load(p);
    return p->set && !p->unlocked;
}

/* The tab was left. */
static void plock_relock(plock *p) {
    p->unlocked = 0;
    p->msg[0] = 0;
}

static int plock_check(plock *p, const char *pin) {
    u8 h[32], diff = 0;
    if (!p->valid) return 0;
    plock_hash(pin, p->salt, h);
    for (int i = 0; i < 32; i++) diff |= h[i] ^ p->hash[i];
    return diff == 0;
}

static int plock_store(plock *p, const char *pin) {
    u8 salt[16], hash[32];
    randomGet(salt, sizeof salt);
    plock_hash(pin, salt, hash);
    FILE *f = fopen(p->file, "w");
    if (!f) return 0;
    fprintf(f, "v1 ");
    for (int i = 0; i < 16; i++) fprintf(f, "%02x", salt[i]);
    fprintf(f, " ");
    for (int i = 0; i < 32; i++) fprintf(f, "%02x", hash[i]);
    int ok = fprintf(f, "\n") > 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) return 0;
    memcpy(p->salt, salt, 16);
    memcpy(p->hash, hash, 32);
    p->set = p->valid = 1;
    p->tries = 0;
    plock_save_tries(p);
    return 1;
}

/* Number pad with hidden digits. Returns 0 if cancelled. */
static int plock_ask(const char *header, char *out, size_t osz) {
    SwkbdConfig kbd;
    out[0] = 0;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return 0;
    swkbdConfigMakePresetPassword(&kbd);
    swkbdConfigSetType(&kbd, SwkbdType_NumPad);
    swkbdConfigSetHeaderText(&kbd, header);
    swkbdConfigSetGuideText(&kbd, "4 to 8 digits");
    swkbdConfigSetStringLenMin(&kbd, PLOCK_MIN);
    swkbdConfigSetStringLenMax(&kbd, PLOCK_MAX);
    Result rc = swkbdShow(&kbd, out, osz);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) { out[0] = 0; return 0; }
    size_t n = strlen(out);
    for (size_t i = 0; i < n; i++)
        if (out[i] < '0' || out[i] > '9') return 0;
    return n >= PLOCK_MIN && n <= PLOCK_MAX;
}

/* Asks for the current PIN; 1 if it was right. */
static int plock_try_unlock(plock *p) {
    char pin[32];
    if (plock_wait_left(p) > 0) return 0;
    if (!plock_ask(p->ask, pin, sizeof pin)) return 0;
    if (plock_check(p, pin)) {
        p->unlocked = 1;
        p->tries = 0;
        p->msg[0] = 0;
        plock_save_tries(p);
        return 1;
    }
    p->tries++;
    plock_save_tries(p);
    plock_start_wait(p);
    snprintf(p->msg, sizeof p->msg, "Wrong PIN.");
    return 0;
}

/* Asks for a new PIN twice and stores it. */
static void plock_set_new(plock *p) {
    char a[32], b[32];
    if (!plock_ask("Choose a PIN", a, sizeof a)) return;
    if (!plock_ask("Enter the same PIN again", b, sizeof b)) return;
    if (strcmp(a, b)) snprintf(p->msg, sizeof p->msg, "The PINs didn't match. Nothing was changed.");
    else if (!plock_store(p, a)) snprintf(p->msg, sizeof p->msg, "Couldn't write to the SD card. Nothing was changed.");
    else snprintf(p->msg, sizeof p->msg, "%s", p->done_set);
}

/* Set, change or remove the PIN. Own small event loop, like settings_screen. */
static void plock_menu(plock *p, SDL_Renderer *ren, TTF_Font *big, TTF_Font *font) {
    SDL_Color white = { 235, 235, 235, 255 }, dim = { 150, 150, 150, 255 };
    plock_load(p);
    p->msg[0] = 0;
    for (;;) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { SDL_PushEvent(&ev); return; }
            if (ev.type != SDL_CONTROLLERBUTTONDOWN) continue;
            switch (ev.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_A:              /* physical B */
                case SDL_CONTROLLER_BUTTON_BACK:
                    p->msg[0] = 0;
                    return;
                case SDL_CONTROLLER_BUTTON_B:              /* physical A: set / change */
                    plock_set_new(p);
                    if (p->set) p->unlocked = 1; /* this visit stays open */
                    break;
                case SDL_CONTROLLER_BUTTON_X:              /* physical Y: remove */
                    if (p->set) {
                        remove(p->file);
                        remove(p->tries_file);
                        plock_reset(p);
                        plock_load(p);                      /* still set if it couldn't be deleted */
                        if (p->set) p->unlocked = 1;
                        snprintf(p->msg, sizeof p->msg, "%s", p->set ? "Couldn't remove the PIN." : p->done_removed);
                    }
                    break;
                default: break;
            }
        }
        SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
        SDL_RenderClear(ren);
        draw_text_centered(ren, big, p->title, SCREEN_W / 2, 150, SCREEN_W - 80, white);
        draw_text_centered(ren, font, p->set ? p->is_set : p->not_set,
                           SCREEN_W / 2, 230, SCREEN_W - 80, white);
        draw_text_centered(ren, font, p->forgot, SCREEN_W / 2, 302, SCREEN_W - 80, dim);
        draw_text_centered(ren, font, p->msg, SCREEN_W / 2, 380, SCREEN_W - 80, white);
        draw_text_centered(ren, font, p->set ? "A: Change PIN    Y: Remove PIN    B: Back" : "A: Set a PIN    B: Back",
                           SCREEN_W / 2, SCREEN_H - 90, SCREEN_W - 80, dim);
        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }
}

/* Shown instead of what's locked. */
static void plock_draw_locked(plock *p, SDL_Renderer *ren, TTF_Font *big, TTF_Font *font) {
    SDL_Color white = { 235, 235, 235, 255 }, dim = { 150, 150, 150, 255 };
    char line[160];
    int left = plock_wait_left(p);
    draw_text_centered(ren, big, p->locked_title, SCREEN_W / 2, SCREEN_H / 2 - 70, SCREEN_W - 80, white);
    if (!p->valid) snprintf(line, sizeof line, "The lock file is damaged. Delete %s from the SD card to reset it.", p->file + 5);
    else if (left > 0) snprintf(line, sizeof line, "Too many wrong PINs. Try again in %d:%02d.", left / 60, left % 60);
    else snprintf(line, sizeof line, "%s%sPress A to enter the PIN.", p->msg, p->msg[0] ? " " : "");
    draw_text_centered(ren, font, line, SCREEN_W / 2, SCREEN_H / 2, SCREEN_W - 80, dim);
}

/* For something entered by a button, not a tab: asks for the PIN right away, then shows the
   lock screen until it's right or given up. 1 = go in. */
static int plock_gate(plock *p, SDL_Renderer *ren, TTF_Font *big, TTF_Font *font) {
    SDL_Color dim = { 150, 150, 150, 255 };
    if (!plock_locked(p)) return 1;
    p->msg[0] = 0;
    if (plock_try_unlock(p)) return 1;
    if (p->valid && !p->msg[0] && plock_wait_left(p) == 0) return 0;   /* cancelled */
    for (;;) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { SDL_PushEvent(&ev); return 0; }
            if (ev.type != SDL_CONTROLLERBUTTONDOWN) continue;
            if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_A) { plock_relock(p); return 0; }   /* physical B */
            if (ev.cbutton.button == SDL_CONTROLLER_BUTTON_B && plock_try_unlock(p)) return 1; /* physical A */
        }
        SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
        SDL_RenderClear(ren);
        plock_draw_locked(p, ren, big, font);
        draw_text_centered(ren, font, "A: Enter PIN    B: Back", SCREEN_W / 2, SCREEN_H - 90, SCREEN_W - 80, dim);
        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }
}
