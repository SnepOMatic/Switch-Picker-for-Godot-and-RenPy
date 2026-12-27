/* updater.h -- installs and updates the engines and the picker from GitHub releases.

   Included by main.c after itch_browse.h (uses its curl and network helpers).

   Every release has a version.json next to its .nro files (written by the repos' release
   workflows, tools/release_manifest.py):
     { "build": 101, "files": [
       { "id": "godot4", "file": "godot4_loader.nro", "version": "4.7.3-b101",
         "build": 101, "size": 92458090, "sha256": "..." }, ... ] }
   The build number comes from GitHub and only goes up; it's what decides if there is an
   update. The installed one is read from the .nro itself (its NACP version string), so
   there is nothing to keep in step. A version without "-b<n>" is a build made on a PC:
   it can be replaced, but isn't reported as out of date.

   Downloads go to <file>.new and only replace the old file once size and SHA-256 match.
   The connection must be verified: unlike the itch.io tab there is no fallback, since
   what's downloaded here is run.

   ".NET for C# games" is a zip instead: the .NET class library both Godot engines need for
   C# games, unpacked into UPD_DOTNET_DIR. Its version is in version.txt there, written last.

   The picker can't replace itself while it runs (its romfs keeps the file open): it's
   downloaded, then main() swaps it in and restarts the picker (upd_apply_self). */

#define GH_RELEASE(repo) "https://github.com/SnepOMatic/" repo "/releases/latest/download/"

enum { UPD_GODOT4 = 0, UPD_GODOT3, UPD_RENPY, UPD_DOTNET, UPD_PICKER, UPD_COUNT };
#define UPD_DOTNET_DIR "sdmc:/switch/godot4/dotnet/"
enum { UPD_REPO_GODOT = 0, UPD_REPO_RENPY, UPD_REPO_PICKER, UPD_REPOS };
static const char *const upd_repo_url[UPD_REPOS] = {
    GH_RELEASE("Godot-for-Nintendo-Switch"), GH_RELEASE("RenPy-Switch"), GH_RELEASE("Switch-Picker-for-Godot-and-RenPy") };

typedef struct {
    const char *id, *name, *def_path;
    int repo;
    char path[300];
    char installed[24];        /* version string, "" = not installed */
    int  installed_build;      /* 0 = built on a PC */
    /* from version.json; avail_build 0 = not known */
    char avail[24], file[80], sha256[65];
    int  avail_build;
    int64_t size;
} upd_item;

static struct {
    SDL_mutex *lock;
    SDL_Thread *thread;
    volatile int quit;             /* the picker is closing: stop */
    int running;                   /* a check or a download */
    int checked;                   /* a check has finished */
    int repo_ok[UPD_REPOS];        /* its version.json was read */
    char error[160];               /* last failure, for the settings screen */
    int downloading;               /* item index, -1 = none */
    int64_t dl_now, dl_total;
    int self_ready;                /* the new picker is downloaded: restart to use it */
    int installed_changed;         /* an engine was installed: refresh the games */
    upd_item item[UPD_COUNT];
} g_upd = {
    .downloading = -1,
    .item = {
        [UPD_GODOT4] = { .id = "godot4", .name = "Godot 4", .def_path = GODOT4_NRO, .repo = UPD_REPO_GODOT },
        [UPD_GODOT3] = { .id = "godot3", .name = "Godot 3", .def_path = GODOT3_NRO, .repo = UPD_REPO_GODOT },
        [UPD_RENPY]  = { .id = "renpy",  .name = "Ren'Py",  .def_path = RENPY_NRO,  .repo = UPD_REPO_RENPY },
        [UPD_DOTNET] = { .id = "dotnet", .name = ".NET (C# games)", .def_path = "sdmc:/switch/dotnet.zip", .repo = UPD_REPO_GODOT },
        [UPD_PICKER] = { .id = "picker", .name = "Game Picker", .def_path = "sdmc:/switch/game_picker.nro", .repo = UPD_REPO_PICKER },
    },
};

/* "4.7.3-b101" -> 101; 0 if there's no build number. */
static int upd_build_of(const char *version) {
    const char *p = strstr(version, "-b");
    if (!p || !isdigit((unsigned char)p[2])) return 0;
    long v = strtol(p + 2, NULL, 10);
    return v > 0 && v < 100000000 ? (int)v : 0;
}

/* Display version from an .nro's NACP. 0 if there's no such file (or it isn't an .nro). */
static int upd_nro_version(const char *path, char *out, size_t osz) {
    out[0] = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t h[0x20], a[0x28];
    char v[17] = "";
    int ok = 0;
    if (fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h + 0x10, "NRO0", 4)) {
        ok = 1;
        long nro_size = (long)rd32(h + 0x18);
        if (fseek(f, nro_size, SEEK_SET) == 0 && fread(a, 1, sizeof a, f) == sizeof a && !memcmp(a, "ASET", 4)) {
            uint64_t nacp = rd32(a + 0x18) | ((uint64_t)rd32(a + 0x1C) << 32);
            uint64_t nsz  = rd32(a + 0x20) | ((uint64_t)rd32(a + 0x24) << 32);
            if (nsz >= 0x3070 && fseek(f, nro_size + (long)nacp + 0x3060, SEEK_SET) == 0)
                if (fread(v, 1, 16, f) != 16) v[0] = 0;
        }
    }
    fclose(f);
    if (ok) snprintf(out, osz, "%s", v[0] ? v : "?");
    return ok;
}

/* The unpacked .NET files: their version, "?" if they were copied by hand (or an update
   was interrupted), "" if there are none. */
static void upd_dotnet_version(char *out, size_t osz) {
    out[0] = 0;
    FILE *f = fopen(UPD_DOTNET_DIR "version.txt", "r");
    if (f) {
        if (!fgets(out, (int)osz, f)) out[0] = 0;
        fclose(f);
        out[strcspn(out, "\r\n")] = 0;
    }
    struct stat st;
    if (stat(DOTNET_CORELIB, &st) != 0) out[0] = 0;
    else if (!out[0]) snprintf(out, osz, "?");
}

static void upd_read_installed(void) {
    for (int i = 0; i < UPD_COUNT; i++) {
        upd_item *it = &g_upd.item[i];
        if (i == UPD_PICKER) snprintf(it->installed, sizeof it->installed, "%s", LOADER_VERSION);  /* the running one */
        else if (i == UPD_DOTNET) upd_dotnet_version(it->installed, sizeof it->installed);
        else upd_nro_version(it->path, it->installed, sizeof it->installed);
        it->installed_build = upd_build_of(it->installed);
    }
}

/* Whether a newer build is known (never for one made on a PC). */
static int upd_has_update(const upd_item *it) {
    return it->installed[0] && it->installed_build > 0 && it->avail_build > it->installed_build;
}

static int upd_any_update(void) {
    int any = 0;
    if (!g_upd.lock) return 0;
    SDL_LockMutex(g_upd.lock);
    for (int i = 0; i < UPD_COUNT; i++) any |= upd_has_update(&g_upd.item[i]);
    if (g_upd.self_ready) any = 1;
    SDL_UnlockMutex(g_upd.lock);
    return any;
}

/* ---- version.json ---- */

/* "key": <string or number> inside [s, e). */
static int upd_json(const char *s, const char *e, const char *key, char *out, size_t osz) {
    char tok[40];
    int n = snprintf(tok, sizeof tok, "\"%s\"", key);
    out[0] = 0;
    for (const char *p = s; p + n < e; p++) {
        if (strncmp(p, tok, (size_t)n)) continue;
        p += n;
        while (p < e && (isspace((unsigned char)*p) || *p == ':')) p++;
        int q = p < e && *p == '"';
        if (q) p++;
        size_t o = 0;
        while (p < e && o + 1 < osz && (q ? *p != '"' : isdigit((unsigned char)*p))) out[o++] = *p++;
        out[o] = 0;
        return o > 0;
    }
    return 0;
}

/* A plain file name, so it can only land where we put it. */
static int upd_name_ok(const char *s, const char *ext) {
    if (!*s || *s == '.' || !ends_with_ci(s, ext)) return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-' && *s != '.') return 0;
    return 1;
}

/* Fills in the items of `repo`. Returns how many were understood. */
static int upd_parse_manifest(const char *js, int repo) {
    int found = 0;
    const char *p = strstr(js, "\"files\"");
    while (p && (p = strchr(p, '{'))) {
        const char *e = strchr(p, '}');
        if (!e) break;
        char id[16], ver[24], file[80], sha[80], num[24], size[24];
        if (upd_json(p, e, "id", id, sizeof id) && upd_json(p, e, "version", ver, sizeof ver) &&
            upd_json(p, e, "file", file, sizeof file) && upd_json(p, e, "sha256", sha, sizeof sha) &&
            upd_json(p, e, "build", num, sizeof num) && upd_json(p, e, "size", size, sizeof size) &&
            strlen(sha) == 64 && strspn(sha, "0123456789abcdef") == 64 && upd_name_ok(file, !strcmp(id, "dotnet") ? ".zip" : ".nro") &&
            atoi(num) > 0 && atoll(size) > 0) {
            for (int i = 0; i < UPD_COUNT; i++) {
                upd_item *it = &g_upd.item[i];
                if (it->repo != repo || strcmp(it->id, id)) continue;
                snprintf(it->avail, sizeof it->avail, "%s", ver);
                snprintf(it->file, sizeof it->file, "%s", file);
                snprintf(it->sha256, sizeof it->sha256, "%s", sha);
                it->avail_build = atoi(num);
                it->size = atoll(size);
                found++;
            }
        }
        p = e;
    }
    return found;
}

/* ---- network (background thread) ---- */

static int upd_progress(void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ud; (void)dltotal; (void)ultotal; (void)ulnow;
    SDL_LockMutex(g_upd.lock);
    if (g_upd.downloading >= 0) g_upd.dl_now = dlnow;
    SDL_UnlockMutex(g_upd.lock);
    return g_upd.quit;
}

static CURL *upd_curl(const char *url) {
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "engine-picker/" LOADER_VERSION);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);         /* redirects too */
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);     /* stalled for 30 s: give up */
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, upd_progress);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 256L * 1024L);
    return c;
}

static void upd_fail(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LockMutex(g_upd.lock);
    vsnprintf(g_upd.error, sizeof g_upd.error, fmt, ap);
    picker_log("update: %s", g_upd.error);
    SDL_UnlockMutex(g_upd.lock);
    va_end(ap);
}

static void upd_check_repos(void) {
    for (int r = 0; r < UPD_REPOS && !g_upd.quit; r++) {
        char url[200];
        snprintf(url, sizeof url, "%sversion.json", upd_repo_url[r]);
        CURL *c = upd_curl(url);
        if (!c) return;
        itch_buf b;
        memset(&b, 0, sizeof b);
        b.limit = 64 * 1024;
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, itch_buf_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
        CURLcode rc = curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(c);
        int ok = 0;
        if (rc == CURLE_OK && b.data) {
            SDL_LockMutex(g_upd.lock);
            ok = upd_parse_manifest((const char *)b.data, r) > 0;
            SDL_UnlockMutex(g_upd.lock);
        }
        itch_buf_free(&b);
        SDL_LockMutex(g_upd.lock);
        g_upd.repo_ok[r] = ok;
        SDL_UnlockMutex(g_upd.lock);
        if (g_upd.quit) return;
        if (status == 404) picker_log("update: no release yet at %s", url);   /* not an error */
        else if (rc != CURLE_OK) upd_fail("Couldn't check for updates (%s).", curl_easy_strerror(rc));
        else if (!ok) upd_fail("Couldn't read the release information of one engine.");
    }
}

typedef struct { FILE *f; Sha256Context sha; int64_t n; int err; } upd_sink;

static size_t upd_write(char *ptr, size_t size, size_t nmemb, void *ud) {
    upd_sink *s = (upd_sink *)ud;
    size_t n = size * nmemb;
    if (fwrite(ptr, 1, n, s->f) != n) { s->err = 1; return 0; }
    sha256ContextUpdate(&s->sha, ptr, n);
    s->n += (int64_t)n;
    return n;
}

/* Puts <path>.new in place of <path>. Horizon can't rename onto an existing file, so the
   old one steps aside first and comes back if anything fails. */
static int upd_swap(const char *path) {
    char neu[320], old[320];
    snprintf(neu, sizeof neu, "%s.new", path);
    snprintf(old, sizeof old, "%s.old", path);
    struct stat st;
    if (stat(neu, &st) != 0) return 0;
    const int had = stat(path, &st) == 0;
    if (had) {
        remove(old);
        if (rename(path, old) != 0) return 0;
    }
    if (rename(neu, path) != 0) {
        if (had) rename(old, path);
        return 0;
    }
    if (had) remove(old);
    return 1;
}

/* Unpacks the .NET files. Only plain names in the folders the engines look in. */
static int upd_unpack_dotnet(const char *zip, const char *version) {
    static const char *const dirs[] = { "framework/", "etc/" };
    zipf z;
    if (!zip_open(&z, zip)) return 0;
    int files = 0, ok = 1;
    mkdir("sdmc:/switch/godot4", 0777);
    mkdir("sdmc:/switch/godot4/dotnet", 0777);
    remove(UPD_DOTNET_DIR "version.txt");
    for (size_t d = 0; d < sizeof dirs / sizeof *dirs; d++) {
        char p[300];
        snprintf(p, sizeof p, UPD_DOTNET_DIR "%.*s", (int)strlen(dirs[d]) - 1, dirs[d]);
        mkdir(p, 0777);
    }
    for (int i = 0; i < z.count && ok && !g_upd.quit; i++) {
        const char *n = z.entries[i].name, *base = NULL;
        for (size_t d = 0; d < sizeof dirs / sizeof *dirs; d++)
            if (!strncmp(n, dirs[d], strlen(dirs[d]))) base = n + strlen(dirs[d]);
        if (!base || !*base || *base == '.' || strlen(n) > 200 ||
            strspn(base, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") != strlen(base)) continue;
        char p[300];
        snprintf(p, sizeof p, UPD_DOTNET_DIR "%s", n);
        ok = zip_extract_to_file(&z, &z.entries[i], p);
        files++;
    }
    zip_close(&z);
    struct stat st;
    if (!ok || g_upd.quit || !files || stat(DOTNET_CORELIB, &st) != 0) return 0;
    FILE *f = fopen(UPD_DOTNET_DIR "version.txt", "w");
    if (!f) return 0;
    fprintf(f, "%s\n", version);
    return fclose(f) == 0;
}

static void upd_download(int idx) {
    upd_item it;
    SDL_LockMutex(g_upd.lock);
    it = g_upd.item[idx];
    SDL_UnlockMutex(g_upd.lock);

    char url[300], neu[320];
    snprintf(url, sizeof url, "%s%s", upd_repo_url[it.repo], it.file);
    snprintf(neu, sizeof neu, "%s.new", it.path);
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/engines", 0777);

    upd_sink s;
    memset(&s, 0, sizeof s);
    s.f = fopen(neu, "wb");
    if (!s.f) { upd_fail("Couldn't write to the SD card."); return; }
    setvbuf(s.f, NULL, _IOFBF, 1024 * 1024);
    sha256ContextCreate(&s.sha);
    CURL *c = upd_curl(url);
    CURLcode rc = CURLE_FAILED_INIT;
    if (c) {
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, upd_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
        curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)it.size);
        rc = curl_easy_perform(c);
        curl_easy_cleanup(c);
    }
    if (fclose(s.f) != 0) s.err = 1;
    if (rc != CURLE_OK || s.err) {
        remove(neu);
        if (!g_upd.quit) upd_fail(s.err ? "Couldn't write to the SD card (is it full?)." : "Download of %s failed: %s.", it.name, curl_easy_strerror(rc));
        return;
    }
    u8 h[32];
    char hex[65];
    sha256ContextGetHash(&s.sha, h);
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", h[i]);
    if (s.n != it.size || strcmp(hex, it.sha256)) {
        remove(neu);
        /* Also when a new release appeared since the check: the file is then a newer one. */
        upd_fail("The %s download didn't match the release. Check again and retry.", it.name);
        return;
    }
    if (idx == UPD_PICKER) {
        SDL_LockMutex(g_upd.lock);
        g_upd.self_ready = 1;
        SDL_UnlockMutex(g_upd.lock);
        picker_log("update: picker %s downloaded, restarting to use it", it.avail);
        return;
    }
    if (idx == UPD_DOTNET) {
        int ok = upd_unpack_dotnet(neu, it.avail);
        remove(neu);
        if (!ok) {
            if (!g_upd.quit) upd_fail("Couldn't unpack the .NET files (is the SD card full?).");
            return;
        }
    } else if (!upd_swap(it.path)) {
        remove(neu);
        upd_fail("Couldn't replace %s. Is it in use?", it.path);
        return;
    }
    picker_log("update: installed %s %s", it.name, it.avail);
    SDL_LockMutex(g_upd.lock);
    upd_read_installed();
    g_upd.installed_changed = 1;
    SDL_UnlockMutex(g_upd.lock);
}

/* arg: item to download, or -1 for a check. */
static int upd_thread(void *arg) {
    int what = (int)(intptr_t)arg;
    if (!itch_net_up()) upd_fail("No internet connection.");
    else if (what < 0) upd_check_repos();
    else upd_download(what);
    SDL_LockMutex(g_upd.lock);
    if (what < 0) g_upd.checked = 1;
    g_upd.downloading = -1;
    g_upd.running = 0;
    SDL_UnlockMutex(g_upd.lock);
    return 0;
}

static int upd_start(int what) {
    if (!g_upd.lock) g_upd.lock = SDL_CreateMutex();
    SDL_LockMutex(g_upd.lock);
    int busy = g_upd.running;
    if (!busy) {
        g_upd.running = 1;
        g_upd.error[0] = 0;
        g_upd.downloading = what;
        g_upd.dl_now = 0;
        g_upd.dl_total = what >= 0 ? g_upd.item[what].size : 0;
    }
    SDL_UnlockMutex(g_upd.lock);
    if (busy) return 0;
    if (g_upd.thread) SDL_WaitThread(g_upd.thread, NULL);      /* the previous one: finished */
    g_upd.thread = SDL_CreateThreadWithStackSize(upd_thread, "updater", 512 * 1024, (void *)(intptr_t)what);
    if (!g_upd.thread) { g_upd.running = 0; g_upd.downloading = -1; return 0; }
    return 1;
}

/* self_path: this .nro (argv[0]), if it's on the SD card. */
static void upd_init(const char *self_path) {
    if (!g_upd.lock) g_upd.lock = SDL_CreateMutex();
    if (self_path && !strncmp(self_path, "sdmc:/", 6) && ends_with_ci(self_path, ".nro"))
        snprintf(g_upd.item[UPD_PICKER].path, sizeof g_upd.item[UPD_PICKER].path, "%s", self_path);
    for (int i = 0; i < UPD_COUNT; i++)
        if (!g_upd.item[i].path[0]) snprintf(g_upd.item[i].path, sizeof g_upd.item[i].path, "%s", g_upd.item[i].def_path);
    for (int i = 0; i < UPD_COUNT; i++) {                      /* left by an interrupted update */
        char neu[320], old[320];
        struct stat st;
        const char *path = g_upd.item[i].path;
        snprintf(neu, sizeof neu, "%s.new", path);
        snprintf(old, sizeof old, "%s.old", path);
        remove(neu);
        if (stat(old, &st) == 0) {
            if (stat(path, &st) != 0) rename(old, path);       /* stopped halfway through the swap */
            else remove(old);
        }
    }
    upd_read_installed();
    if (g_cfg.check_updates) upd_start(-1);
}

static void upd_shutdown(void) {
    g_upd.quit = 1;
    if (g_upd.thread) { SDL_WaitThread(g_upd.thread, NULL); g_upd.thread = NULL; }
}

/* From main(), once the UI is gone and romfs is unmounted. */
static void upd_apply_self(void) {
    const char *path = g_upd.item[UPD_PICKER].path;
    if (!upd_swap(path)) {
        picker_log("update: couldn't replace %s, restarting the old one", path);
    } else {
        picker_log("update: replaced %s, restarting", path);
    }
    char arg[320];
    snprintf(arg, sizeof arg, "\"%s\"", path);
    envSetNextLoad(path, arg);
}
