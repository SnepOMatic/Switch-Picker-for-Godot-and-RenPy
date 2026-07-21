/* Native boot-time game picker — see game_picker.h. Runs BEFORE Python/Ren'Py:
   it draws its own SDL window, and on selection tears that window down (but leaves
   SDL video up, like show_logos) so Ren'Py can create its own window afterwards. */

#include <switch.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_ttf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <stdint.h>
#include <dirent.h>
#include <strings.h>
#include <zlib.h>
#include <sys/stat.h>

#include "game_picker.h"

#define FONT_PATH   "romfs:/Contents/DejaVuSans.ttf"

#define BADGE_RENPY_PATH   "romfs:/Contents/badge_renpy.png"
#define BADGE_GODOT3_PATH   "romfs:/Contents/badge_godot3.png"
#define BADGE_GODOT4_PATH   "romfs:/Contents/badge_godot4.png"

#define MAX_GAMES   256
#define COLS        4
#define ICON        256
#define BADGE		64
#define CELL_W      320          /* 1280 / COLS */
#define TITLE_H     40
#define ROW_H       (ICON + TITLE_H + 28)
#define HEADER_H    52           /* fixed "Ren'Py Loader" banner at the top */
#define FOOTER_H    40           /* fixed version / game-count strip at the bottom */
#define TOP_MARGIN  (HEADER_H + 20)   /* grid starts below the header banner */
#define SCREEN_W    1280
#define SCREEN_H    720

/* Engine version shown in the footer. Kept in one place so it can be overridden at
   build time (-DRENPY_LOADER_VERSION=\"x.y.z\"); otherwise it tracks the built engine. */
#ifndef LOADER_VERSION
#define LOADER_VERSION "1.0.0"
#endif

/* ---------------------------------------------------------------------------
   Variables
--------------------------------------------------------------------------- */

u64 cur_progid = 0;
AccountUid userID = {0};

/* Set by loaders_exist(); declared extern in game_picker.h. */
int RENPY_FOUND  = 0;
int GODOT3_FOUND = 0;
int GODOT4_FOUND = 0;

SDL_Texture * renpy_badge;
SDL_Texture * godot3_badge;
SDL_Texture * godot4_badge;

/* ---------------------------------------------------------------------------
   Structs
--------------------------------------------------------------------------- */

typedef struct {
    char    *name;
    uint16_t method;   /* 0 = stored, 8 = deflate */
    uint32_t csize, usize, lho;
} zentry;

typedef struct {
    FILE   *f;
    zentry *entries;
    int     count;
} zipf;

typedef struct {
    char         path[600];
    char         title[256];
    char         kind[8];
    char         engine[8]; /* "renpy" or "godot" */
    char         root[288];
    int          godot_major; /* 3 or 4 when engine is "godot" */
    SDL_Texture *icon;      /* NULL => placeholder tile */
	int			 enabled;
} game_entry;

typedef struct {
    const char *dir;
    const char *engine;
} scan_dir;

/* ---------------------------------------------------------------------------
   Minimal ZIP reader (central directory + raw-deflate via zlib). Enough to list
   entries, detect the game root, and extract a named file (the icon).
--------------------------------------------------------------------------- */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Little-endian scalar reads straight from a FILE (used by the Godot .pck reader). */
static int frd_u32(FILE *f, uint32_t *v) {
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) return 0;
    *v = rd32(b);
    return 1;
}
static int frd_u64(FILE *f, uint64_t *v) {
    uint32_t lo, hi;
    if (!frd_u32(f, &lo) || !frd_u32(f, &hi)) return 0;
    *v = ((uint64_t)hi << 32) | lo;
    return 1;
}

static void zip_close(zipf *z) {
    if (z->entries) {
        for (int i = 0; i < z->count; i++) free(z->entries[i].name);
        free(z->entries);
    }
    if (z->f) fclose(z->f);
    memset(z, 0, sizeof *z);
}

static int zip_open(zipf *z, const char *path) {
    memset(z, 0, sizeof *z);
    z->f = fopen(path, "rb");
    if (!z->f) return 0;

    fseek(z->f, 0, SEEK_END);
    long fsz = ftell(z->f);
    if (fsz < 22) { zip_close(z); return 0; }

    /* Find the End Of Central Directory record in the last <=64KB. */
    long scan = fsz > 66000 ? 66000 : fsz;
    uint8_t *buf = (uint8_t *)malloc(scan);
    if (!buf) { zip_close(z); return 0; }
    fseek(z->f, fsz - scan, SEEK_SET);
    if (fread(buf, 1, scan, z->f) != (size_t)scan) { free(buf); zip_close(z); return 0; }

    long eo = -1;
    for (long i = scan - 22; i >= 0; i--) {
        if (buf[i] == 0x50 && buf[i+1] == 0x4b && buf[i+2] == 0x05 && buf[i+3] == 0x06) { eo = i; break; }
    }
    if (eo < 0) { free(buf); zip_close(z); return 0; }

    uint16_t total = rd16(buf + eo + 10);
    uint32_t cdoff = rd32(buf + eo + 16);
    free(buf);
    if (total == 0) { zip_close(z); return 0; }

    z->entries = (zentry *)calloc(total, sizeof(zentry));
    if (!z->entries) { zip_close(z); return 0; }

    fseek(z->f, cdoff, SEEK_SET);
    for (int i = 0; i < total; i++) {
        uint8_t hdr[46];
        if (fread(hdr, 1, 46, z->f) != 46) break;
        if (rd32(hdr) != 0x02014b50) break;
        uint16_t nlen = rd16(hdr + 28), elen = rd16(hdr + 30), clen = rd16(hdr + 32);
        zentry *e = &z->entries[z->count];
        e->method = rd16(hdr + 10);
        e->csize  = rd32(hdr + 20);
        e->usize  = rd32(hdr + 24);
        e->lho    = rd32(hdr + 42);
        e->name   = (char *)malloc(nlen + 1);
        if (!e->name) break;
        if (fread(e->name, 1, nlen, z->f) != nlen) { free(e->name); break; }
        e->name[nlen] = 0;
        fseek(z->f, elen + clen, SEEK_CUR);
        z->count++;
    }
    return z->count > 0;
}

static zentry *zip_find(zipf *z, const char *name) {
    for (int i = 0; i < z->count; i++)
        if (strcmp(z->entries[i].name, name) == 0) return &z->entries[i];
    return NULL;
}

/* Extract an entry into a malloc'd buffer (caller frees). Returns NULL on error. */
static void *zip_extract(zipf *z, zentry *e, size_t *out_size) {
    uint8_t lh[30];
    fseek(z->f, e->lho, SEEK_SET);
    if (fread(lh, 1, 30, z->f) != 30 || rd32(lh) != 0x04034b50) return NULL;
    uint16_t nlen = rd16(lh + 26), elen = rd16(lh + 28);
    long data_off = (long)e->lho + 30 + nlen + elen;

    uint8_t *cbuf = (uint8_t *)malloc(e->csize ? e->csize : 1);
    if (!cbuf) return NULL;
    fseek(z->f, data_off, SEEK_SET);
    if (fread(cbuf, 1, e->csize, z->f) != e->csize) { free(cbuf); return NULL; }

    if (e->method == 0) { *out_size = e->csize; return cbuf; }   /* stored */

    uint8_t *ubuf = (uint8_t *)malloc(e->usize ? e->usize : 1);
    if (!ubuf) { free(cbuf); return NULL; }
    z_stream s;
    memset(&s, 0, sizeof s);
    s.next_in = cbuf; s.avail_in = e->csize;
    s.next_out = ubuf; s.avail_out = e->usize;
    if (inflateInit2(&s, -MAX_WBITS) != Z_OK) { free(cbuf); free(ubuf); return NULL; }
    int r = inflate(&s, Z_FINISH);
    inflateEnd(&s);
    free(cbuf);
    if (r != Z_STREAM_END) { free(ubuf); return NULL; }
    *out_size = e->usize;
    return ubuf;
}

/* Detect the game root + kind. APK: an entry under assets/x-game/. ZIP: an entry
   whose path has a "game/" component. Fills kind ("apk"/"zip") and root. */
static int detect_game(zipf *z, char *kind, char *root, size_t rootsz) {
    for (int i = 0; i < z->count; i++) {
        if (strncmp(z->entries[i].name, "assets/x-game/", 14) == 0) {
            strcpy(kind, "apk");
            snprintf(root, rootsz, "assets/x-game/");
            return 1;
        }
    }
    for (int i = 0; i < z->count; i++) {
        const char *n = z->entries[i].name;
        const char *g = strstr(n, "game/");
        if (g && (g == n || g[-1] == '/')) {
            size_t plen = (size_t)(g - n) + 5;   /* include "game/" */
            if (plen < rootsz) {
                memcpy(root, n, plen);
                root[plen] = 0;
                strcpy(kind, "zip");
                return 1;
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
   Pre-checks
--------------------------------------------------------------------------- */

static void loaders_exist(void) {

    FILE *f;

    f = fopen(RENPY_NRO, "rb");
    if (f) {
        RENPY_FOUND = 1;
        fclose(f);
    }

    f = fopen(GODOT3_NRO, "rb");
    if (f) {
        GODOT3_FOUND = 1;
        fclose(f);
    }

    f = fopen(GODOT4_NRO, "rb");
    if (f) {
        GODOT4_FOUND = 1;
        fclose(f);
    }
}

/* ---------------------------------------------------------------------------
   Game list
--------------------------------------------------------------------------- */

static const scan_dir SCAN_DIRS[] = {
    { RENPY_GAMES_DIR, "renpy" },
    { GODOT_GAMES_DIR, "godot" },
    { NULL,            NULL    }
};

static int ends_with_ci(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcasecmp(s + ls - lf, suffix) == 0;
}

static int is_candidate(const char *engine, const char *fn) {
    if (strcmp(engine, "renpy") == 0)
        return ends_with_ci(fn, ".zip") || ends_with_ci(fn, ".apk");
    if (strcmp(engine, "godot") == 0)
        return ends_with_ci(fn, ".pck") || ends_with_ci(fn, ".apk");
    return 0;
}

/* Read Godot engine major (3 or 4) from a .pck header. Returns 0 if unreadable. */
static int detect_godot_pck_major(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;

    uint8_t hdr[20];
    if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr) {
        fclose(f);
        return 0;
    }
    fclose(f);

    if (memcmp(hdr, "GDPC", 4) != 0)
        return 0;

    uint32_t pack_format = rd32(hdr + 4);
    uint32_t ver_major   = rd32(hdr + 8);

    if (ver_major == 3 || ver_major == 4)
        return (int)ver_major;
    if (ver_major > 4)
        return 4;

    /* Some third-party packers leave ver_major unset; fall back like the Godot loader. */
    if (ver_major <= 0)
        return (pack_format >= 2) ? 4 : 3;

    return 3;
}

/* Godot .pck (GDPC) flag bits, mirrored from Godot's core/io/file_access_pack.h. */
#define GPCK_DIR_ENCRYPTED   (1u << 0)
#define GPCK_FILE_ENCRYPTED  (1u << 0)
#define GPCK_FILE_REMOVAL    (1u << 1)

/* Extract the project icon (any entry whose path ends in "icon.png") from a Godot
   .pck for the grid tile. A .pck is Godot's GDPC format, not a zip. Handles the 3.x
   layout (format v1, 32- OR 64-bit entry offsets — this fork/upstream differ) and the
   4.x layouts (v2/v3/v4: pack_flags + file_base + optional dir_offset + per-entry
   flags). Encrypted packs or any parse anomaly return NULL (caller draws a placeholder).
   Returns malloc'd PNG bytes; caller frees. */
static uint8_t *godot_pck_extract_icon(const char *path, uint32_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    uint32_t magic = 0, version = 0, tmp = 0;
    if (!frd_u32(f, &magic) || magic != 0x43504447u /* 'GDPC' */) { fclose(f); return NULL; }
    if (!frd_u32(f, &version)) { fclose(f); return NULL; }
    if (!frd_u32(f, &tmp) || !frd_u32(f, &tmp) || !frd_u32(f, &tmp)) { fclose(f); return NULL; } /* ver maj/min/patch */

    uint64_t file_base = 0;      /* data offsets are relative to this (v2+); 0 for v1 */
    int has_entry_flags = 0;     /* v2+ store a per-entry flags u32 */

    if (version == 1) {
        for (int i = 0; i < 16; i++) if (!frd_u32(f, &tmp)) { fclose(f); return NULL; }  /* reserved */
    } else if (version == 2 || version == 3 || version == 4) {
        uint32_t pack_flags = 0;
        if (!frd_u32(f, &pack_flags)) { fclose(f); return NULL; }
        if (pack_flags & GPCK_DIR_ENCRYPTED) { fclose(f); return NULL; }   /* can't read encrypted dir */
        if (!frd_u64(f, &file_base)) { fclose(f); return NULL; }
        has_entry_flags = 1;
        if (version == 3 || version == 4) {
            uint64_t dir_offset = 0;                       /* directory lives elsewhere */
            if (!frd_u64(f, &dir_offset)) { fclose(f); return NULL; }
            if (fseek(f, (long)dir_offset, SEEK_SET) != 0) { fclose(f); return NULL; }
        } else { /* v2: 16 reserved u32, directory follows inline */
            for (int i = 0; i < 16; i++) if (!frd_u32(f, &tmp)) { fclose(f); return NULL; }
        }
    } else {
        fclose(f); return NULL;
    }

    uint32_t file_count = 0;
    if (!frd_u32(f, &file_count) || file_count == 0 || file_count > 200000u) { fclose(f); return NULL; }

    /* v1 offset width probe: for a sub-4GB pack the high dword of a 64-bit offset is
       0, whereas in a 32-bit pack that dword is the first file's (non-zero) size. */
    int off64 = 1;
    if (version == 1) {
        long save = ftell(f);
        uint32_t sl = 0, lo = 0, hi = 0;
        if (!frd_u32(f, &sl) || sl == 0 || sl > 4096u) { fclose(f); return NULL; }
        if (fseek(f, (long)sl, SEEK_CUR) != 0) { fclose(f); return NULL; }
        if (!frd_u32(f, &lo) || !frd_u32(f, &hi)) { fclose(f); return NULL; }
        off64 = (hi == 0);
        if (fseek(f, save, SEEK_SET) != 0) { fclose(f); return NULL; }
    }

    uint64_t icon_ofs = 0, icon_size = 0;
    int found = 0;
    for (uint32_t i = 0; i < file_count && !found; i++) {
        uint32_t sl = 0;
        if (!frd_u32(f, &sl) || sl == 0 || sl > 4096u) break;
        char name[4097];
        if (fread(name, 1, sl, f) != sl) break;
        name[sl] = 0;

        uint64_t ofs = 0, size = 0;
        if (version == 1 && !off64) {
            uint32_t o = 0, s = 0;
            if (!frd_u32(f, &o) || !frd_u32(f, &s)) break;
            ofs = o; size = s;
        } else {
            if (!frd_u64(f, &ofs) || !frd_u64(f, &size)) break;
        }
        uint8_t md5[16];
        if (fread(md5, 1, 16, f) != 16) break;
        uint32_t flags = 0;
        if (has_entry_flags && !frd_u32(f, &flags)) break;

        if (!(flags & GPCK_FILE_REMOVAL) && !(flags & GPCK_FILE_ENCRYPTED) &&
            ends_with_ci(name, "icon.png")) {
            icon_ofs  = (version >= 2) ? (file_base + ofs) : ofs;
            icon_size = size;
            found = 1;
        }
    }

    if (!found || icon_size == 0 || icon_size > 8u * 1024u * 1024u) { fclose(f); return NULL; }

    uint8_t *buf = (uint8_t *)malloc(icon_size);
    if (!buf) { fclose(f); return NULL; }
    if (fseek(f, (long)icon_ofs, SEEK_SET) != 0 || fread(buf, 1, icon_size, f) != icon_size) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    *out_len = (uint32_t)icon_size;
    return buf;
}

/* Extract window_icon.png bytes from an already-opened archive (caller frees). */
static uint8_t *extract_icon_png(zipf *z, const char *kind, const char *root, uint32_t *out_len) {
    char ip[400];
    if (strcmp(kind, "apk") == 0)
        snprintf(ip, sizeof ip, "%sx-gui/x-window_icon.png", root);
    else
        snprintf(ip, sizeof ip, "%sgui/window_icon.png", root);

    zentry *e = zip_find(z, ip);
    if (!e) return NULL;

    size_t sz = 0;
    void *png = zip_extract(z, e, &sz);
    if (!png) return NULL;
    *out_len = (uint32_t)sz;
    return (uint8_t *)png;
}

/* Decode PNG (or any IMG-supported) bytes into a texture. */
static SDL_Texture *tex_from_png(SDL_Renderer *ren, const uint8_t *png, uint32_t len) {
    if (!png || !len) return NULL;
    SDL_Texture *tex = NULL;
    SDL_RWops *rw = SDL_RWFromConstMem(png, (int)len);
    if (rw) {
        SDL_Surface *surf = IMG_Load_RW(rw, 1 /* free rw */);
        if (surf) {
            tex = SDL_CreateTextureFromSurface(ren, surf);
            SDL_FreeSurface(surf);
        }
    }
    return tex;
}

/* Minimal extractor for a top-level "key": "value" string in flat JSON. Assumes a
   NUL-terminated buffer. Returns 1 and fills out on success. The token search is
   quote-delimited ("name"), so it won't match keys like "icon_name". */
static int json_get_string(const char *json, const char *key, char *out, size_t osz) {
    char tok[64];
    int n = snprintf(tok, sizeof tok, "\"%s\"", key);
    const char *p = strstr(json, tok);
    if (!p) return 0;
    p += n;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < osz) {
        if (*p == '\\' && p[1]) p++;   /* skip the backslash, copy the escaped char */
        out[o++] = *p++;
    }
    out[o] = 0;
    return o > 0;
}

/* APK games carry a human name in assets/x-android.json (key "name"), and also in
   the game's x-cache/x-build_info.json. Try both; return 1 if a name was found. */
static int apk_name_from_json(zipf *z, const char *root, char *out, size_t osz) {
    char bi[400];
    snprintf(bi, sizeof bi, "%sx-cache/x-build_info.json", root);
    const char *candidates[2] = { "assets/x-android.json", bi };

    for (int c = 0; c < 2; c++) {
        zentry *e = zip_find(z, candidates[c]);
        if (!e) continue;
        size_t sz = 0;
        void *raw = zip_extract(z, e, &sz);
        if (!raw) continue;
        char *js = (char *)malloc(sz + 1);
        if (!js) { free(raw); continue; }
        memcpy(js, raw, sz);
        js[sz] = 0;
        free(raw);
        int ok = json_get_string(js, "name", out, osz);
        free(js);
        if (ok && out[0]) return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
   Metadata cache — persisting scan results speeds up subsequent boots. The slow
   part of scanning is opening each archive (central-directory scan + zlib inflate
   of the icon) just to read its title and icon; caching those keyed by
   (path, size, mtime) lets an unchanged game skip all of that next run. The cache
   lives on the SD card so it survives across launches. Scalars are stored
   little-endian (the Switch is LE, but this keeps the format explicit/portable).
--------------------------------------------------------------------------- */

#define CACHE_PATH    "sdmc:/switch/game_picker.cache"
#define CACHE_MAGIC   0x48435047u   /* 'GPCH' */
#define CACHE_VERSION 2u   /* bumped: v2 caches Godot .pck icons (v1 stored none) */

typedef struct {
    char    *path;
    uint64_t size;
    uint64_t mtime;
    char     title[256];
    char     kind[8];
    char     engine[8];
    char     root[288];
    int      godot_major;
    uint8_t *icon_png;   /* raw window_icon.png bytes; NULL if the game has none */
    uint32_t icon_len;
} cache_rec;

typedef struct {
    cache_rec *recs;
    int        count, cap;
} meta_cache;

/* --- little-endian writers --- */
static void wr_u32(FILE *f, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    fwrite(b, 1, 4, f);
}
static void wr_u64(FILE *f, uint64_t v) { wr_u32(f, (uint32_t)v); wr_u32(f, (uint32_t)(v >> 32)); }
static void wr_blob(FILE *f, const void *p, uint32_t n) { wr_u32(f, n); if (n) fwrite(p, 1, n, f); }
static void wr_str(FILE *f, const char *s) { uint32_t n = s ? (uint32_t)strlen(s) : 0; wr_blob(f, s, n); }

/* --- bounds-checked reads over an in-memory buffer --- */
typedef struct { const uint8_t *p; size_t len, off; } rbuf;

static int rd_u32(rbuf *b, uint32_t *v) {
    if (b->off + 4 > b->len) return 0;
    const uint8_t *q = b->p + b->off;
    *v = (uint32_t)q[0] | ((uint32_t)q[1] << 8) | ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
    b->off += 4;
    return 1;
}
static int rd_u64(rbuf *b, uint64_t *v) {
    uint32_t lo, hi;
    if (!rd_u32(b, &lo) || !rd_u32(b, &hi)) return 0;
    *v = ((uint64_t)hi << 32) | lo;
    return 1;
}
static int rd_str(rbuf *b, char *out, size_t osz) {
    uint32_t n;
    if (!rd_u32(b, &n)) return 0;
    if (b->off + n > b->len) return 0;
    size_t c = (n < osz - 1) ? n : osz - 1;
    memcpy(out, b->p + b->off, c);
    out[c] = 0;
    b->off += n;
    return 1;
}
static int rd_blob(rbuf *b, uint8_t **out, uint32_t *n) {
    uint32_t len;
    if (!rd_u32(b, &len)) return 0;
    if (b->off + len > b->len) return 0;
    if (len) {
        *out = (uint8_t *)malloc(len);
        if (!*out) return 0;
        memcpy(*out, b->p + b->off, len);
    } else {
        *out = NULL;
    }
    b->off += len;
    *n = len;
    return 1;
}

static void cache_load(meta_cache *mc, const char *path) {
    memset(mc, 0, sizeof *mc);

    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 12) { fclose(f); return; }   /* smaller than the header can't be valid */

    uint8_t *data = (uint8_t *)malloc(fsz);
    if (!data) { fclose(f); return; }
    if (fread(data, 1, fsz, f) != (size_t)fsz) { free(data); fclose(f); return; }
    fclose(f);

    rbuf b = { data, (size_t)fsz, 0 };
    uint32_t magic, ver, count;
    if (!rd_u32(&b, &magic) || magic != CACHE_MAGIC)   { free(data); return; }
    if (!rd_u32(&b, &ver)   || ver   != CACHE_VERSION) { free(data); return; }
    if (!rd_u32(&b, &count)) { free(data); return; }

    mc->recs = (cache_rec *)calloc(count ? count : 1, sizeof(cache_rec));
    if (!mc->recs) { free(data); return; }
    mc->cap = (int)(count ? count : 1);

    for (uint32_t i = 0; i < count; i++) {
        cache_rec *r = &mc->recs[mc->count];
        char pbuf[600];
        if (!rd_str(&b, pbuf, sizeof pbuf)) break;
        r->path = strdup(pbuf);
        if (!r->path) break;
        if (!rd_u64(&b, &r->size))  break;
        if (!rd_u64(&b, &r->mtime)) break;
        if (!rd_str(&b, r->title,  sizeof r->title))  break;
        if (!rd_str(&b, r->kind,   sizeof r->kind))   break;
        if (!rd_str(&b, r->engine, sizeof r->engine)) break;
        if (!rd_str(&b, r->root,   sizeof r->root))   break;
        uint32_t gm;
        if (!rd_u32(&b, &gm)) break;
        r->godot_major = (int)gm;
        if (!rd_blob(&b, &r->icon_png, &r->icon_len)) break;
        mc->count++;
    }
    free(data);
}

/* A record is a valid hit only if size AND mtime still match — so a replaced or
   edited game (even one restored to the same path) is transparently re-parsed. */
static cache_rec *cache_find(meta_cache *mc, const char *path, uint64_t size, uint64_t mtime) {
    for (int i = 0; i < mc->count; i++) {
        cache_rec *r = &mc->recs[i];
        if (r->path && r->size == size && r->mtime == mtime && strcmp(r->path, path) == 0)
            return r;
    }
    return NULL;
}

static cache_rec *cache_append(meta_cache *mc) {
    if (mc->count >= mc->cap) {
        int ncap = mc->cap ? mc->cap * 2 : 16;
        cache_rec *nr = (cache_rec *)realloc(mc->recs, ncap * sizeof(cache_rec));
        if (!nr) return NULL;
        mc->recs = nr;
        mc->cap  = ncap;
    }
    cache_rec *r = &mc->recs[mc->count++];
    memset(r, 0, sizeof *r);
    return r;
}

/* Append a record, taking private copies of path + icon bytes (caller keeps its own). */
static void cache_put(meta_cache *mc, const char *path, uint64_t size, uint64_t mtime,
                      const game_entry *g, const uint8_t *icon, uint32_t icon_len) {
    cache_rec *r = cache_append(mc);
    if (!r) return;
    r->path  = strdup(path);
    r->size  = size;
    r->mtime = mtime;
    snprintf(r->title,  sizeof r->title,  "%s", g->title);
    snprintf(r->kind,   sizeof r->kind,   "%s", g->kind);
    snprintf(r->engine, sizeof r->engine, "%s", g->engine);
    snprintf(r->root,   sizeof r->root,   "%s", g->root);
    r->godot_major = g->godot_major;
    if (icon && icon_len) {
        r->icon_png = (uint8_t *)malloc(icon_len);
        if (r->icon_png) {
            memcpy(r->icon_png, icon, icon_len);
            r->icon_len = icon_len;
        }
    }
}

static void cache_save(const meta_cache *mc, const char *path) {
    //mkdir("sdmc:/switch", 0777);   /* normally already present; ignore EEXIST */
    FILE *f = fopen(path, "wb");
    if (!f) { printf("[picker] cannot write cache %s\n", path); return; }
    wr_u32(f, CACHE_MAGIC);
    wr_u32(f, CACHE_VERSION);
    wr_u32(f, (uint32_t)mc->count);
    for (int i = 0; i < mc->count; i++) {
        const cache_rec *r = &mc->recs[i];
        wr_str(f, r->path);
        wr_u64(f, r->size);
        wr_u64(f, r->mtime);
        wr_str(f, r->title);
        wr_str(f, r->kind);
        wr_str(f, r->engine);
        wr_str(f, r->root);
        wr_u32(f, (uint32_t)r->godot_major);
        wr_blob(f, r->icon_png, r->icon_len);
    }
    fclose(f);
}

static void cache_free(meta_cache *mc) {
    for (int i = 0; i < mc->count; i++) {
        free(mc->recs[i].path);
        free(mc->recs[i].icon_png);
    }
    free(mc->recs);
    memset(mc, 0, sizeof *mc);
}

/* Boot "Loading..." screen with progress; defined below in the rendering helpers,
   forward-declared here so scan_games() can call it. */
static void draw_loading(SDL_Renderer *ren, SDL_Texture *logo, TTF_Font *big,
                         TTF_Font *small, int cur, int total);

/* Enabled = the matching engine loader is present on the SD card. */
static int engine_enabled(const char *engine, int godot_major) {
    if (strcmp(engine, "godot") == 0)
        return godot_major >= 4 ? GODOT4_FOUND : GODOT3_FOUND;
    return RENPY_FOUND;
}

static int scan_games(game_entry *games, int max, SDL_Renderer *ren,
                      TTF_Font *big, TTF_Font *small) {
    /* Logo behind the loading text (drawn at 50% opacity); reuse splash.png. */
    SDL_Texture *logo = IMG_LoadTexture(ren, "romfs:/Contents/splash.png");

    /* Load last run's metadata cache for lookups, and build a fresh one to save.
       Rebuilding (rather than mutating) prunes entries for games that were removed. */
    meta_cache old_cache, new_cache;
    cache_load(&old_cache, CACHE_PATH);
    memset(&new_cache, 0, sizeof new_cache);
    int cache_hits = 0, cache_parsed = 0;

    struct dirent *de;

    /* Pass 1: count candidate files so the loading screen can show "game x of y".
       We re-open each directory for pass 2 rather than rewinddir(), which is unreliable
       on the Switch SD devoptab — it left the stream at EOF, so pass 2 found nothing
       and the picker reported "no games". */
    int total = 0;
    for (int di = 0; SCAN_DIRS[di].dir; di++) {
        DIR *d = opendir(SCAN_DIRS[di].dir);
        if (!d) {
            printf("[picker] cannot open %s\n", SCAN_DIRS[di].dir);
            continue;
        }
        while ((de = readdir(d))) {
            if (is_candidate(SCAN_DIRS[di].engine, de->d_name)) total++;
        }
        closedir(d);
    }

    /* Pass 2: process each candidate, updating the loading screen as we go. */
    int n = 0, idx = 0;
    for (int di = 0; SCAN_DIRS[di].dir && n < max; di++) {
        const char *dir = SCAN_DIRS[di].dir;
        const char *engine = SCAN_DIRS[di].engine;
        DIR *d = opendir(dir);
        if (!d) {
            printf("[picker] cannot re-open %s\n", dir);
            continue;
        }

        while ((de = readdir(d)) && n < max) {
            const char *fn = de->d_name;
            if (!is_candidate(engine, fn)) continue;

            idx++;
            draw_loading(ren, logo, big, small, idx, total);

            game_entry g;
            memset(&g, 0, sizeof g);
            snprintf(g.path, sizeof g.path, "%s%s", dir, fn);
            snprintf(g.engine, sizeof g.engine, "%s", engine);

            /* Cache key: path + size + mtime. */
            struct stat stbuf;
            uint64_t fsize = 0, fmtime = 0;
            if (stat(g.path, &stbuf) == 0) {
                fsize  = (uint64_t)stbuf.st_size;
                fmtime = (uint64_t)stbuf.st_mtime;
            }

            /* Cache hit: reuse the parsed metadata and rebuild the icon texture from the
               cached PNG bytes — no archive open, no inflate, no JSON parse. */
            cache_rec *hit = cache_find(&old_cache, g.path, fsize, fmtime);
            if (hit) {
                snprintf(g.title,  sizeof g.title,  "%s", hit->title);
                snprintf(g.kind,   sizeof g.kind,   "%s", hit->kind);
                snprintf(g.engine, sizeof g.engine, "%s", hit->engine);
                snprintf(g.root,   sizeof g.root,   "%s", hit->root);
                g.godot_major = hit->godot_major;
                g.icon        = tex_from_png(ren, hit->icon_png, hit->icon_len);
                g.enabled     = engine_enabled(g.engine, g.godot_major);
                cache_put(&new_cache, g.path, fsize, fmtime, &g, hit->icon_png, hit->icon_len);
                games[n++] = g;
                cache_hits++;
                continue;
            }
            cache_parsed++;

            if (strcmp(engine, "godot") == 0) {
                int major = detect_godot_pck_major(g.path);
                if (major != 3 && major != 4) {
                    printf("[picker] not a Godot pck (or unknown version): %s\n", fn);
                    continue;
                }
                strcpy(g.kind, major >= 4 ? "pck4" : "pck3");
                g.godot_major = major;
				g.enabled = engine_enabled(g.engine, major);
                snprintf(g.title, sizeof g.title, "%s", fn);
                char *dot = strrchr(g.title, '.');
                if (dot) *dot = 0;
                uint32_t gicon_len = 0;
                uint8_t *gicon_png = godot_pck_extract_icon(g.path, &gicon_len);
                g.icon = tex_from_png(ren, gicon_png, gicon_len);
                cache_put(&new_cache, g.path, fsize, fmtime, &g, gicon_png, gicon_len);
                free(gicon_png);
                games[n++] = g;
                printf("[picker] godot %d game: '%s' -> %s (icon=%s)\n",
                       major, g.title, g.path, g.icon ? "yes" : "placeholder");
                continue;
            }

            zipf z;
            if (!zip_open(&z, g.path)) { printf("[picker] not a zip: %s\n", fn); continue; }
            if (!detect_game(&z, g.kind, g.root, sizeof g.root)) {
                printf("[picker] no game/ in %s\n", fn);
                zip_close(&z);
                continue;
            }

            /* Title: APKs carry a real name in assets/x-android.json (or the game's
               x-build_info.json); prefer that. Otherwise (and for zips) use the filename
               without its extension. */
            int got_title = 0;
            if (strcmp(g.kind, "apk") == 0)
                got_title = apk_name_from_json(&z, g.root, g.title, sizeof g.title);
            if (!got_title) {
                snprintf(g.title, sizeof g.title, "%s", fn);
                char *dot = strrchr(g.title, '.');
                if (dot) *dot = 0;
            }

            uint32_t icon_len = 0;
            uint8_t *icon_png = extract_icon_png(&z, g.kind, g.root, &icon_len);
            g.icon = tex_from_png(ren, icon_png, icon_len);
            zip_close(&z);
			g.enabled = engine_enabled(g.engine, g.godot_major);
            cache_put(&new_cache, g.path, fsize, fmtime, &g, icon_png, icon_len);
            free(icon_png);
            games[n++] = g;
            printf("[picker] renpy game: '%s' (kind=%s, root=%s, icon=%s)\n",
                   g.title, g.kind, g.root, g.icon ? "yes" : "placeholder");
        }
        closedir(d);
    }

    /* Persist the freshly-built cache for next boot, then release both. */
    cache_save(&new_cache, CACHE_PATH);
    printf("[picker] metadata cache: %d hit(s), %d parsed, %d saved -> %s\n",
           cache_hits, cache_parsed, new_cache.count, CACHE_PATH);
    cache_free(&old_cache);
    cache_free(&new_cache);

    if (logo) SDL_DestroyTexture(logo);
    return n;
}

/* Load the SELECTED game's gui/main_menu.png into a texture, for use as the boot
   splash. Reads the archive/kind/root from the env vars the picker set on selection.
   Returns NULL if there's no selection or the game ships no main_menu.png; the caller
   then falls back to the default splash.png. Caller owns the returned texture. */
SDL_Texture *load_selected_game_splash(SDL_Renderer *ren) {
    const char *path = getenv("RENPY_SWITCH_GAME_ARCHIVE");
    const char *kind = getenv("RENPY_SWITCH_GAME_KIND");
    const char *root = getenv("RENPY_SWITCH_GAME_ROOT");
    if (!path || !kind || !root) return NULL;

    zipf z;
    if (!zip_open(&z, path)) return NULL;

    char ip[400];
    if (strcmp(kind, "apk") == 0)
        snprintf(ip, sizeof ip, "%sx-gui/x-main_menu.png", root);   /* apk x-prefixes */
    else
        snprintf(ip, sizeof ip, "%sgui/main_menu.png", root);

    SDL_Texture *tex = NULL;
    zentry *e = zip_find(&z, ip);
    if (e) {
        size_t sz = 0;
        void *png = zip_extract(&z, e, &sz);
        if (png) {
            SDL_RWops *rw = SDL_RWFromConstMem(png, (int)sz);
            if (rw) {
                SDL_Surface *surf = IMG_Load_RW(rw, 1 /* free rw */);
                if (surf) {
                    tex = SDL_CreateTextureFromSurface(ren, surf);
                    SDL_FreeSurface(surf);
                }
            }
            free(png);
        }
    }
    zip_close(&z);
    return tex;
}

/* ---------------------------------------------------------------------------
   Rendering helpers
--------------------------------------------------------------------------- */

static void draw_text_centered(SDL_Renderer *ren, TTF_Font *font, const char *text,
                               int cx, int y, int max_w, SDL_Color col) {
    if (!font || !text[0]) return;
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, text, col);
    if (!s) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, s);
    int w = s->w, h = s->h;
    SDL_FreeSurface(s);
    if (!t) return;
    /* Truncate (crop) wide text to max_w rather than scaling the whole texture into
       it, which would squish long titles horizontally. */
    SDL_Rect src = { 0, 0, w, h };
    if (w > max_w) { src.w = max_w; w = max_w; }
    SDL_Rect dst = { cx - w / 2, y, w, h };
    SDL_RenderCopy(ren, t, &src, &dst);
    SDL_DestroyTexture(t);
}

/* Draw text with its LEFT edge at x (top at y). */
static void draw_text_left(SDL_Renderer *ren, TTF_Font *font, const char *text,
                           int x, int y, SDL_Color col) {
    if (!font || !text || !text[0]) return;
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, text, col);
    if (!s) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, s);
    int w = s->w, h = s->h;
    SDL_FreeSurface(s);
    if (!t) return;
    SDL_Rect dst = { x, y, w, h };
    SDL_RenderCopy(ren, t, NULL, &dst);
    SDL_DestroyTexture(t);
}

/* Draw text with its RIGHT edge at x (top at y). */
static void draw_text_right(SDL_Renderer *ren, TTF_Font *font, const char *text,
                            int x, int y, SDL_Color col) {
    if (!font || !text || !text[0]) return;
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, text, col);
    if (!s) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, s);
    int w = s->w, h = s->h;
    SDL_FreeSurface(s);
    if (!t) return;
    SDL_Rect dst = { x - w, y, w, h };
    SDL_RenderCopy(ren, t, NULL, &dst);
    SDL_DestroyTexture(t);
}

/* Boot "Loading..." screen: the Ren'Py logo (splash.png) at 50% opacity behind a
   centered "Loading..." with a smaller "Reading game x of y" progress line under it. */
static void draw_loading(SDL_Renderer *ren, SDL_Texture *logo, TTF_Font *big,
                         TTF_Font *small, int cur, int total) {
    SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
    SDL_RenderClear(ren);

    /* Logo behind at 50% opacity, contain-fit centered (never upscaled). */
    if (logo) {
        int lw = 0, lh = 0;
        SDL_QueryTexture(logo, NULL, NULL, &lw, &lh);
        if (lw > 0 && lh > 0) {
            double sx = (double)SCREEN_W / lw, sy = (double)SCREEN_H / lh;
            double s = sx < sy ? sx : sy;
            if (s > 1.0) s = 1.0;
            int dw = (int)(lw * s), dh = (int)(lh * s);
            SDL_Rect dst = { (SCREEN_W - dw) / 2, (SCREEN_H - dh) / 2, dw, dh };
            SDL_SetTextureBlendMode(logo, SDL_BLENDMODE_BLEND);
            SDL_SetTextureAlphaMod(logo, 128);          /* ~50% */
            SDL_RenderCopy(ren, logo, NULL, &dst);
        }
    }

    SDL_Color white = { 235, 235, 235, 255 };
    SDL_Color dim   = { 170, 170, 170, 255 };
    draw_text_centered(ren, big, "Loading...", SCREEN_W / 2, SCREEN_H / 2 + 130, SCREEN_W - 40, white);

    if (total > 0) {
        char buf[64];
        snprintf(buf, sizeof buf, "Reading game %d of %d", cur, total);
        draw_text_centered(ren, small, buf, SCREEN_W / 2, SCREEN_H / 2 + 165, SCREEN_W - 40, dim);
    }

    SDL_RenderPresent(ren);
}

/* ---------------------------------------------------------------------------
   nxlink — SDL/GPU apps can't use the libnx console; redirect printf to the
   host terminal when launched via:  nxlink -a <switch-ip> -s game_picker.nro
--------------------------------------------------------------------------- */

#include <unistd.h>
#include <arpa/inet.h>

static int s_nxlink_sock = -1;

static void init_nxlink(void) {
    if (R_FAILED(socketInitializeDefault()))
        return;

    s_nxlink_sock = nxlinkStdio();
    if (s_nxlink_sock >= 0)
        printf("[picker] nxlink connected to %s\n", inet_ntoa(__nxlink_host));
    else
        socketExit();
}

static void deinit_nxlink(void) {
    if (s_nxlink_sock >= 0) {
        close(s_nxlink_sock);
        socketExit();
        s_nxlink_sock = -1;
    }
}

/* ---------------------------------------------------------------------------
   Public entry point
--------------------------------------------------------------------------- */

void userAppExit(void) {
    deinit_nxlink();
    romfsExit();
    nsExit();
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
	
	nsInitialize();
    /* fs, sdmc, and the wall-clock time service (timeInitialize + __libnx_init_time)
       are already brought up by libnx's default __appInit() before this hook runs, so
       we don't repeat them. The clock matters for saves: without it time() returns
       epoch 0 and files are stamped 1970. */

    /* romfs is NOT mounted by the default __appInit(); mount it ourselves or every
       "romfs:/..." access (splash.png, DejaVuSans.ttf, the chdir below) fails and the
       picker draws a blank dark screen with no splash and no text. */
    Result rc_romfs = romfsInit();
    if (R_FAILED(rc_romfs)) {
        printf("[picker] romfsInit failed: 0x%x\n", rc_romfs);
        fflush(stdout);
    }

    init_nxlink();
	
    printf("[picker] starting\n");
    fflush(stdout);
    Result rc = accountInitialize(AccountServiceType_Application);
    if (R_SUCCEEDED(rc)) {
        rc = accountGetPreselectedUser(&userID);
        accountExit();
    }

    if (!accountUidIsValid(&userID)) {
        printf("No user selected. Game cannot start.\n");
        fflush(stdout);
        svcSleepThread(2000000000ULL);
        return 0;
    }
	
	chdir("romfs:/Contents");
    setlocale(LC_ALL, "C");
	setenv("MESA_NO_ERROR", "1", 1);
    setenv("SDL_VIDEO_DOUBLE_BUFFER", "1", 1);
    setenv("vblank_mode", "0", 1);
    setenv("RENPY_GL_VSYNC", "0", 1);

	loaders_exist();
	
    /* Native game picker: scan sdmc:/renpy/ and sdmc:/godot/ for .apk/.zip/.pck games and show a 256x256
       icon grid. */
    int picked = game_picker_run();

    if (picked) {
        const char *engine = getenv("SWITCH_GAME_ENGINE");
        const char *nro = RENPY_NRO;
        char arg[1024];

        /* The selection must travel on the COMMAND LINE: env vars set with setenv()
           do NOT survive envSetNextLoad (a fresh process is launched). Each engine's
           loader boots whatever its argv names — the Godot runtime via --main-pack,
           the Ren'Py loader via --archive/--kind/--root. argv[0] is the nro path. */
        if (engine && strcmp(engine, "godot") == 0) {
            const char *major = getenv("GODOT_SWITCH_ENGINE_MAJOR");
            nro = (major && atoi(major) >= 4) ? GODOT4_NRO : GODOT3_NRO;
            const char *pck = getenv("GODOT_SWITCH_GAME_PCK");
            snprintf(arg, sizeof arg, "%s \"%s\" --main-pack \"%s\"",
                     nro, nro, pck ? pck : "");
        } else {
            const char *path = getenv("RENPY_SWITCH_GAME_ARCHIVE");
            const char *kind = getenv("RENPY_SWITCH_GAME_KIND");
            const char *root = getenv("RENPY_SWITCH_GAME_ROOT");
            snprintf(arg, sizeof arg,
                     "%s --archive \"%s\" --kind \"%s\" --root \"%s\"",
                     nro, path ? path : "", kind ? kind : "", root ? root : "");
        }

        /* If we were launched over nxlink, forward its host token so the chained
           engine reconnects its stdout/stderr to the same terminal — otherwise we
           can't see why it fails (the picker's own nxlink is torn down on exit).
           No-op when not launched via nxlink (__nxlink_host is 0). Same trick the
           standalone Godot loader uses. */
        if (__nxlink_host.s_addr != 0) {
            char tok[24];
            snprintf(tok, sizeof tok, " %08x_NXLINK_", __nxlink_host.s_addr);
            strncat(arg, tok, sizeof arg - strlen(arg) - 1);
        }

        printf("[picker] chaining to %s (engine=%s)\n    args: %s\n",
               nro, engine ? engine : "renpy", arg);
        if (engine && strcmp(engine, "godot") == 0)
            printf("[picker] godot major=%s pck=%s\n",
                   getenv("GODOT_SWITCH_ENGINE_MAJOR") ? getenv("GODOT_SWITCH_ENGINE_MAJOR") : "?",
                   getenv("GODOT_SWITCH_GAME_PCK") ? getenv("GODOT_SWITCH_GAME_PCK") : "(none)");

        /* Confirm the target loader NRO actually exists and is non-empty before we
           hand off — a missing/zero-byte/stale runtime is the usual reason a chain
           "just closes" back to hbmenu. */
        struct stat nro_st;
        if (stat(nro, &nro_st) != 0)
            printf("[picker] ERROR: loader NRO missing: %s\n", nro);
        else if (nro_st.st_size == 0)
            printf("[picker] ERROR: loader NRO is 0 bytes: %s\n", nro);
        else
            printf("[picker] loader NRO ok: %s (%lld bytes)\n",
                   nro, (long long)nro_st.st_size);
        fflush(stdout);

        envSetNextLoad(nro, arg);
    }

    appletLockExit();
    return 0;
}

/* Full-memory (application) mode gives homebrew the RAM the engines need; applet
   mode (e.g. launched through the album) is capped far lower. The picker itself is
   tiny and runs either way, but the engine it chains into inherits the same limit
   and would run out of memory — so we refuse to proceed out of applet mode. This
   matches the engines' own check (see RenpySwitch main.c). */
static int in_full_memory_mode(void) {
    AppletType at = appletGetAppletType();
    return at == AppletType_Application || at == AppletType_SystemApplication;
}

/* Blocking full-screen warning shown when we're in low-memory (applet) mode. There
   is no safe way forward, so this loops until the user presses anything and the
   caller then exits without launching an engine. */
static void show_lowmem_warning(SDL_Renderer *ren, TTF_Font *big, TTF_Font *small) {
    SDL_Color white = { 235, 235, 235, 255 };
    SDL_Color warn  = { 255, 170,  90, 255 };
    SDL_Color dim   = { 170, 170, 170, 255 };

    int done = 0;
    while (!done) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT ||
                ev.type == SDL_CONTROLLERBUTTONDOWN ||
                ev.type == SDL_KEYDOWN ||
                ev.type == SDL_FINGERDOWN)
                done = 1;
        }

        SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
        SDL_RenderClear(ren);

        int cx = SCREEN_W / 2, y = 140, maxw = SCREEN_W - 120;
        draw_text_centered(ren, big,   "Full-memory mode required", cx, y, maxw, warn);  y += 72;
        draw_text_centered(ren, small, "This launcher is running in applet mode, which has too",  cx, y, maxw, white); y += 34;
        draw_text_centered(ren, small, "little memory. The game engine it launches would run",     cx, y, maxw, white); y += 34;
        draw_text_centered(ren, small, "out of memory and crash.",                                 cx, y, maxw, white); y += 60;
        draw_text_centered(ren, small, "Relaunch homebrew in full-memory (application) mode —",    cx, y, maxw, dim);   y += 34;
        draw_text_centered(ren, small, "e.g. through a title-takeover forwarder — then try again.", cx, y, maxw, dim);  y += 72;
        draw_text_centered(ren, big,   "Press any button to exit", cx, y, maxw, white);

        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }
}

int game_picker_run(void) {
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) < 0) {
        printf("[picker] SDL init failed: %s\n", SDL_GetError());
        return 0;
    }
    IMG_Init(IMG_INIT_PNG);
    TTF_Init();

    SDL_Window *win = SDL_CreateWindow("Picker", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       SCREEN_W, SCREEN_H, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
    if (!win) { printf("[picker] window failed: %s\n", SDL_GetError()); return 0; }
    /* No PRESENTVSYNC: on the Switch the GL swap can block on a vblank/fence that
       never returns (the same reason Ren'Py runs with vsync off). SDL_Delay paces us. */
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    if (!ren) { SDL_DestroyWindow(win); printf("[picker] renderer failed: %s\n", SDL_GetError()); return 0; }
    SDL_RenderSetLogicalSize(ren, SCREEN_W, SCREEN_H);

	printf("[picker] Opening Font: %s\n", FONT_PATH); 

    TTF_Font *font       = TTF_OpenFont(FONT_PATH, 22);
    TTF_Font *title_font = TTF_OpenFont(FONT_PATH, 30);

    /* Open all controllers so any pad works. */
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) SDL_GameControllerOpen(i);

    /* Gate: in applet (low-memory) mode the engine we'd chain to would OOM, so warn
       and quit without a selection instead of scanning/launching. */
    if (!in_full_memory_mode()) {
        printf("[picker] applet (low-memory) mode detected — refusing to launch an engine.\n");
        fflush(stdout);
        show_lowmem_warning(ren, title_font, font);
        if (font) TTF_CloseFont(font);
        if (title_font) TTF_CloseFont(title_font);
        TTF_Quit();
        IMG_Quit();
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);
        return 0;
    }
	
	renpy_badge = IMG_LoadTexture(ren, BADGE_RENPY_PATH);
	godot3_badge = IMG_LoadTexture(ren, BADGE_GODOT3_PATH);
	godot4_badge = IMG_LoadTexture(ren, BADGE_GODOT4_PATH);


    game_entry *games = (game_entry *)calloc(MAX_GAMES, sizeof(game_entry));
    int count = games ? scan_games(games, MAX_GAMES, ren, title_font, font) : 0;

    int chosen = -1, sel = 0, scroll = 0;
    int running = 1;
    int follow_sel = 0;                 /* snap view to `sel` only right after D-pad nav */
    int touch_down = 0, touch_moved = 0;
    int touch_start_x = 0, touch_start_y = 0, touch_last_y = 0;
    SDL_TouchID touch_id = 0;

    SDL_Color white = { 235, 235, 235, 255 };
    SDL_Color dim   = { 150, 150, 150, 255 };

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            /* Quit to hbmenu with the Switch's physical B or +. Handled before the
               count check so the "no games found" screen isn't a dead-end. NOTE: SDL
               uses positional (Xbox) names on Switch, so physical B is
               SDL_CONTROLLER_BUTTON_A (bottom) and physical A is _BUTTON_B (right). */
            if (ev.type == SDL_QUIT ||
                (ev.type == SDL_CONTROLLERBUTTONDOWN &&
                 (ev.cbutton.button == SDL_CONTROLLER_BUTTON_A ||
                  ev.cbutton.button == SDL_CONTROLLER_BUTTON_START))) {
                chosen = -1;
                running = 0;
                continue;
            }
            if (count == 0) continue;   /* no games: only quit is available */
            if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  if (sel > 0)         { sel--;        follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if (sel < count - 1) { sel++;        follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:    if (sel - COLS >= 0) { sel -= COLS;  follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  if (sel + COLS < count) { sel += COLS; follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_B:   /* Switch physical A (right) = confirm/launch */
						if (games[sel].enabled) {
							chosen = sel;
							running = 0;
						} else {
							printf("[picker] loader missing for '%s' (engine=%s)\n",
								   games[sel].title, games[sel].engine);
						}
						break;
                    default: break;
                }
            } else if (ev.type == SDL_FINGERDOWN) {
                /* Just remember where the touch began. Scrolling is driven by polling
                   the live finger position each frame (below); tap-vs-swipe is decided
                   on release. NOTHING is selected on touch-down. */
                touch_down    = 1;
                touch_moved   = 0;
                touch_id      = ev.tfinger.touchId;
                touch_start_x = (int)(ev.tfinger.x * SCREEN_W);
                touch_start_y = (int)(ev.tfinger.y * SCREEN_H);
                touch_last_y  = touch_start_y;
            } else if (ev.type == SDL_FINGERUP) {
                /* Compare release to start: if the finger travelled, it was a swipe
                   (scrolled, selects nothing). Otherwise it's a tap -> select. This
                   works even if the platform never sent motion events. */
                int ux = (int)(ev.tfinger.x * SCREEN_W);
                int uy = (int)(ev.tfinger.y * SCREEN_H);
                int adx = ux - touch_start_x, ady = uy - touch_start_y;
                if (adx < 0) adx = -adx;
                if (ady < 0) ady = -ady;
                if (adx > 12 || ady > 12) touch_moved = 1;
                if (touch_down && !touch_moved) {
                    int tx = touch_start_x, ty = touch_start_y;
                    for (int i = 0; i < count; i++) {
                        int col = i % COLS, row = i / COLS;
                        int ix = col * CELL_W + (CELL_W - ICON) / 2;
                        int iy = TOP_MARGIN + row * ROW_H - scroll;
                        if (tx >= ix && tx < ix + ICON && ty >= iy && ty < iy + ICON) {
                            if (games[i].enabled) {
								chosen = i;
								running = 0;
							}
							break;
                        }
                    }
                }
                touch_down = 0;
            }
        }

        /* Drag-to-scroll: poll the live finger position every frame while a touch is
           held. This does not depend on SDL_FINGERMOTION events being delivered. */
        if (touch_down && count > 0 && SDL_GetNumTouchFingers(touch_id) > 0) {
            SDL_Finger *fin = SDL_GetTouchFinger(touch_id, 0);
            if (fin) {
                int y = (int)(fin->y * SCREEN_H);
                int x = (int)(fin->x * SCREEN_W);
                scroll -= (y - touch_last_y);      /* the list follows the finger */
                touch_last_y = y;
                int dx = x - touch_start_x, dy = y - touch_start_y;
                if (dx < 0) dx = -dx;
                if (dy < 0) dy = -dy;
                if (dx > 12 || dy > 12) touch_moved = 1;   /* past this, it's a swipe */
            }
        }

        if (count > 0) {
            /* After D-pad navigation, snap the view so the selected row is visible.
               Touch swipes scroll freely and deliberately do NOT trigger this. */
            if (follow_sel) {
                int row = sel / COLS;
                int rowtop = TOP_MARGIN + row * ROW_H - scroll;
                if (rowtop < TOP_MARGIN) scroll -= (TOP_MARGIN - rowtop);
                int rowbot = rowtop + ROW_H;
                if (rowbot > SCREEN_H - FOOTER_H) scroll += (rowbot - (SCREEN_H - FOOTER_H));
                follow_sel = 0;
            }

            /* Clamp scroll to the content range so touch swipes can't overscroll past
               the first/last row. */
            int rows = (count + COLS - 1) / COLS;
            int max_scroll = TOP_MARGIN + rows * ROW_H - (SCREEN_H - FOOTER_H);
            if (max_scroll < 0) max_scroll = 0;
            
			
            if (scroll < 0) scroll = 0;
            if (scroll > max_scroll) scroll = max_scroll;

        }

        SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
        SDL_RenderClear(ren);

        if (count == 0) {
            draw_text_centered(ren, title_font, "No valid games found in sdmc:/renpy/ or sdmc:/godot/",
                               SCREEN_W / 2, SCREEN_H / 2 - 40, SCREEN_W - 80, white);
            draw_text_centered(ren, font, "Put a valid .zip, .apk or .pck there and relaunch.",
                               SCREEN_W / 2, SCREEN_H / 2 + 8, SCREEN_W - 80, dim);
            draw_text_centered(ren, font, "Press B to exit.",
                               SCREEN_W / 2, SCREEN_H / 2 + 42, SCREEN_W - 80, dim);
        } else {
            for (int i = 0; i < count; i++) {
                int col = i % COLS, row = i / COLS;
                int ix = col * CELL_W + (CELL_W - ICON) / 2;
                int iy = TOP_MARGIN + row * ROW_H - scroll;
                if (iy + ROW_H < 0 || iy > SCREEN_H) continue;   /* offscreen */

                if (i == sel) {   /* highlight border */
                    SDL_Rect hl = { ix - 8, iy - 8, ICON + 16, ICON + 16 };
                    SDL_SetRenderDrawColor(ren, 90, 160, 255, 255);
                    SDL_RenderFillRect(ren, &hl);
                }

                SDL_Rect icon_dst = { ix, iy, ICON, ICON };
                if (games[i].icon) {
					if (games[i].enabled) {
						SDL_RenderCopy(ren, games[i].icon, NULL, &icon_dst);
					} else {
						SDL_SetTextureColorMod(games[i].icon, 120, 120, 120);   // fade
						SDL_SetTextureAlphaMod(games[i].icon, 160);             // semi-transparent
						SDL_RenderCopy(ren, games[i].icon, NULL, &icon_dst);
						SDL_SetTextureColorMod(games[i].icon, 255, 255, 255);   // restore
						SDL_SetTextureAlphaMod(games[i].icon, 255);
					}
				} else {
					SDL_SetRenderDrawColor(ren,
						games[i].enabled ? 60 : 40,
						games[i].enabled ? 64 : 40,
						games[i].enabled ? 72 : 40,
						255);
					SDL_RenderFillRect(ren, &icon_dst);

					SDL_Color qcol = games[i].enabled ? dim : (SDL_Color){20, 22, 28, 255};//100, 100, 100, 255};
					draw_text_centered(ren, title_font, "?", ix + ICON / 2, iy + ICON / 2 - 20,
									   ICON, qcol);
				}

				SDL_Rect badge_dst = { ix, iy, BADGE, BADGE };
				if (strcmp(games[i].engine, "renpy") == 0)
					SDL_RenderCopy(ren, renpy_badge, NULL, &badge_dst);
				
				if (strcmp(games[i].engine, "godot") == 0) {
					/* Use the major detected during scan — never re-read the .pck from
					   the SD card here, this runs every frame for every visible tile. */
					if (games[i].godot_major >= 4)
						SDL_RenderCopy(ren, godot4_badge, NULL, &badge_dst);
					else
						SDL_RenderCopy(ren, godot3_badge, NULL, &badge_dst);
				}
				
                SDL_Color tcol;

				if (!games[i].enabled)
					tcol = (SDL_Color){120, 120, 120, 255};   // faded title
				else
					tcol = (i == sel ? white : dim);

				draw_text_centered(ren, font, games[i].title,
								   ix + ICON / 2, iy + ICON + 6,
								   CELL_W - 8, tcol);

            }
        }

        /* Fixed chrome, drawn last so it sits above any scrolled icons: a header
           banner ("Game Engine Loader") and a footer strip (engine version + game count). */
        SDL_SetRenderDrawColor(ren, 14, 15, 20, 255);
        SDL_Rect topbar = { 0, 0, SCREEN_W, HEADER_H };
        SDL_RenderFillRect(ren, &topbar);
        SDL_Rect botbar = { 0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H };
        SDL_RenderFillRect(ren, &botbar);

        draw_text_centered(ren, title_font, "Game Engine Loader", SCREEN_W / 2, 8, SCREEN_W - 40, white);

        char verbuf[64], cntbuf[48];
        snprintf(verbuf, sizeof verbuf, "Loader Version: %s", LOADER_VERSION);
        snprintf(cntbuf, sizeof cntbuf, "Games found: %d", count);
        int footer_y = SCREEN_H - FOOTER_H + 8;
        draw_text_left(ren, font, verbuf, 20, footer_y, dim);
        draw_text_right(ren, font, cntbuf, SCREEN_W - 20, footer_y, dim);
        draw_text_centered(ren, font, "A: Launch    B: Exit", SCREEN_W / 2, footer_y, SCREEN_W / 2, dim);

        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }

    /* Record the choice as env vars for renpy.loader.find_switch_archive(). */
    int rv = 0;
    if (chosen >= 0 && chosen < count) {
		
		
        setenv("SWITCH_GAME_ENGINE", games[chosen].engine, 1);
        if (strcmp(games[chosen].engine, "godot") == 0) {
            setenv("GODOT_SWITCH_GAME_PCK", games[chosen].path, 1);
            char major_buf[8];
            snprintf(major_buf, sizeof major_buf, "%d", games[chosen].godot_major);
            setenv("GODOT_SWITCH_ENGINE_MAJOR", major_buf, 1);
        } else {
            setenv("RENPY_SWITCH_GAME_ARCHIVE", games[chosen].path, 1);
            setenv("RENPY_SWITCH_GAME_KIND",    games[chosen].kind, 1);
            setenv("RENPY_SWITCH_GAME_ROOT",    games[chosen].root, 1);
        }
        printf("[picker] selected '%s' -> %s (engine=%s, kind=%s)\n",
               games[chosen].title, games[chosen].path,
               games[chosen].engine, games[chosen].kind);
        rv = 1;
    }

    /* Tear the picker fully down — including SDL video — EXACTLY like show_logos, so
       Ren'Py then re-initialises SDL/Mesa from a clean state (the known-good boot
       path: one GPU teardown+reinit, which is proven to work within a run). */
    for (int i = 0; i < count; i++)
        if (games[i].icon) SDL_DestroyTexture(games[i].icon);
    free(games);
    if (renpy_badge)  SDL_DestroyTexture(renpy_badge);
    if (godot3_badge) SDL_DestroyTexture(godot3_badge);
    if (godot4_badge) SDL_DestroyTexture(godot4_badge);
    if (font) TTF_CloseFont(font);
    if (title_font) TTF_CloseFont(title_font);
    TTF_Quit();
    IMG_Quit();
	
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);

    return rv;
}
