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
#include <stdarg.h>
#include <dirent.h>
#include <strings.h>
#include <zlib.h>
#include <sys/stat.h>

#include "game_picker.h"


#define FONT_PATH   "romfs:/Contents/DejaVuSans.ttf"

#define BADGE_RENPY_PATH   "romfs:/Contents/badge_renpy.png"
#define BADGE_GODOT3_PATH   "romfs:/Contents/badge_godot3.png"
#define BADGE_GODOT4_PATH   "romfs:/Contents/badge_godot4.png"
#define BADGE_GODOT_PATH    "romfs:/Contents/badge_godot.png"   /* no version: itch browse */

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
int GODOT3_MONO_FOUND = 0; /* Godot 3 + .NET class library present */
int GODOT4_MONO_FOUND = 0; /* C# build of Godot 4 + .NET class library present */

SDL_Texture * renpy_badge;
SDL_Texture * godot3_badge;
SDL_Texture * godot4_badge;
SDL_Texture * godot_badge;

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
    int          csharp;      /* Godot C#/.NET game: needs a .NET runtime we don't have yet */
    SDL_Texture *icon;      /* NULL => placeholder tile */
	int			 enabled;
    int          scan_index;  /* order found on the SD card */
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

static int ends_with_ci(const char *s, const char *suffix);

/* Godot Android export (.apk): the project's files sit loose under assets/
   (both engines mount that directory as res:// when given the .apk as their main
   pack). Returns the engine major (4 if there's an assets/.godot/ import cache,
   otherwise 3), or 0 if the APK isn't a Godot export. */
static int detect_godot_apk_major(zipf *z) {
    int has_project = 0, has_godot4 = 0;
    for (int i = 0; i < z->count; i++) {
        const char *n = z->entries[i].name;
        if (strcmp(n, "assets/project.binary") == 0 || strcmp(n, "assets/project.godot") == 0)
            has_project = 1;
        else if (strncmp(n, "assets/.godot/", 14) == 0)
            has_godot4 = 1;
    }
    if (!has_project) return 0;
    return has_godot4 ? 4 : 3;
}

/* Project icon of a Godot APK: assets/icon.png, else the first loose *icon.png under
   assets/ (not the import caches). Returns malloc'd PNG bytes or NULL. */
static uint8_t *godot_apk_extract_icon(zipf *z, uint32_t *out_len) {
    zentry *e = zip_find(z, "assets/icon.png");
    for (int i = 0; !e && i < z->count; i++) {
        const char *n = z->entries[i].name;
        if (strncmp(n, "assets/", 7) == 0 && strncmp(n, "assets/.import/", 15) != 0 &&
            strncmp(n, "assets/.godot/", 14) != 0 && ends_with_ci(n, "icon.png"))
            e = &z->entries[i];
    }
    if (!e) return NULL;
    size_t sz = 0;
    uint8_t *png = (uint8_t *)zip_extract(z, e, &sz);
    if (!png || sz < 8 || memcmp(png, "\x89PNG", 4) != 0) { free(png); return NULL; }
    *out_len = (uint32_t)sz;
    return png;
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

    /* godot4_loader.nro includes .NET support (one engine for GDScript and C#
       games); C# games also need the .NET class library on the SD card. */
    if (GODOT4_FOUND) {
        f = fopen(DOTNET_CORELIB, "rb");
        if (f) {
            GODOT4_MONO_FOUND = 1;
            fclose(f);
        } else {
            printf("[picker] no .NET class library (%s): C# games stay disabled\n", DOTNET_CORELIB);
        }
    }
    if (GODOT3_FOUND) {
        f = fopen(DOTNET_CORELIB, "rb");
        if (f) {
            GODOT3_MONO_FOUND = 1;
            fclose(f);
        }
    }
}

/* C# games run on the same engines, given the .NET files on the SD card. */
static int csharp_enabled(int godot_major) {
    return godot_major >= 4 ? GODOT4_MONO_FOUND : GODOT3_MONO_FOUND;
}

/* ---------------------------------------------------------------------------
   Game list
--------------------------------------------------------------------------- */

static scan_dir SCAN_DIRS[] = {
    { RENPY_GAMES_DIR, "renpy" },
    { GODOT_GAMES_DIR, "godot" },
    { NULL,            NULL    }
};

/* Hidden alternative library: L3 + '-' (left stick click with minus) in the picker
   toggles to sdmc:/renpy_alt/ and sdmc:/godot_alt/ (own metadata cache) and back. */
static int g_alt_library = 0;
static const char *g_cache_path = "sdmc:/switch/game_picker.cache";

/* True if p_other is currently held on the controller that sent the event. */
static int picker_chord_held(SDL_JoystickID p_which, SDL_GameControllerButton p_other) {
    SDL_GameController *gc = SDL_GameControllerFromInstanceID(p_which);
    return gc && SDL_GameControllerGetButton(gc, p_other);
}

/* L3 + '-' (left stick click with minus) toggles between the normal and the hidden library.
   Not "hold at startup": Horizon hides buttons already held when an app gains
   focus until they are released, so the picker can't see a held-through-launch L3
   (hbmenu's hold-R works only because Atmosphere's loader checks it, not the app). */
static void picker_set_library(int p_alt) {
    g_alt_library = p_alt;
    SCAN_DIRS[0].dir = p_alt ? RENPY_GAMES_DIR_ALT : RENPY_GAMES_DIR;
    SCAN_DIRS[1].dir = p_alt ? GODOT_GAMES_DIR_ALT : GODOT_GAMES_DIR;
    g_cache_path = p_alt ? "sdmc:/switch/game_picker_alt.cache" : "sdmc:/switch/game_picker.cache";
    printf("[picker] library: %s\n", p_alt ? "alternative (renpy_alt, godot_alt)" : "normal");
}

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

/* Godot .pck (GDPC) flag bits, mirrored from Godot's core/io/file_access_pack.h. */
#define GPCK_DIR_ENCRYPTED   (1u << 0)
#define GPCK_FILE_ENCRYPTED  (1u << 0)
#define GPCK_FILE_REMOVAL    (1u << 1)

/* Directory walk callback: name is the entry path as stored (normally "res://..."),
   ofs is the ABSOLUTE file offset of its data. Return non-zero to stop the walk. */
typedef int (*pck_entry_cb)(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags);

/* Walk a Godot .pck's file directory. Handles the 3.x layout (format v1, 32- OR 64-bit
   entry offsets — this fork/upstream differ) and the 4.x layouts (v2/v3/v4:
   pack_flags + file_base + optional dir_offset + per-entry flags). Optionally returns
   the header's engine major. Returns 0 if the pack can't be read (not GDPC, encrypted
   directory, parse anomaly). */
static int godot_pck_walk(const char *path, pck_entry_cb cb, void *ctx, uint32_t *r_hdr_major) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;

    uint32_t magic = 0, version = 0, vmaj = 0, tmp = 0;
    if (!frd_u32(f, &magic) || magic != 0x43504447u /* 'GDPC' */) { fclose(f); return 0; }
    if (!frd_u32(f, &version)) { fclose(f); return 0; }
    if (!frd_u32(f, &vmaj) || !frd_u32(f, &tmp) || !frd_u32(f, &tmp)) { fclose(f); return 0; } /* ver maj/min/patch */
    if (r_hdr_major) *r_hdr_major = vmaj;

    uint64_t file_base = 0;      /* data offsets are relative to this (v2+); 0 for v1 */
    int has_entry_flags = 0;     /* v2+ store a per-entry flags u32 */

    if (version == 1) {
        for (int i = 0; i < 16; i++) if (!frd_u32(f, &tmp)) { fclose(f); return 0; }  /* reserved */
    } else if (version == 2 || version == 3 || version == 4) {
        uint32_t pack_flags = 0;
        if (!frd_u32(f, &pack_flags)) { fclose(f); return 0; }
        if (pack_flags & GPCK_DIR_ENCRYPTED) { fclose(f); return 0; }   /* can't read encrypted dir */
        if (!frd_u64(f, &file_base)) { fclose(f); return 0; }
        has_entry_flags = 1;
        if (version == 3 || version == 4) {
            uint64_t dir_offset = 0;                       /* directory lives elsewhere */
            if (!frd_u64(f, &dir_offset)) { fclose(f); return 0; }
            if (fseek(f, (long)dir_offset, SEEK_SET) != 0) { fclose(f); return 0; }
        } else { /* v2: 16 reserved u32, directory follows inline */
            for (int i = 0; i < 16; i++) if (!frd_u32(f, &tmp)) { fclose(f); return 0; }
        }
    } else {
        fclose(f); return 0;
    }

    uint32_t file_count = 0;
    if (!frd_u32(f, &file_count) || file_count == 0 || file_count > 200000u) { fclose(f); return 0; }

    /* v1 offset width probe: for a sub-4GB pack the high dword of a 64-bit offset is
       0, whereas in a 32-bit pack that dword is the first file's (non-zero) size. */
    int off64 = 1;
    if (version == 1) {
        long save = ftell(f);
        uint32_t sl = 0, lo = 0, hi = 0;
        if (!frd_u32(f, &sl) || sl == 0 || sl > 4096u) { fclose(f); return 0; }
        if (fseek(f, (long)sl, SEEK_CUR) != 0) { fclose(f); return 0; }
        if (!frd_u32(f, &lo) || !frd_u32(f, &hi)) { fclose(f); return 0; }
        off64 = (hi == 0);
        if (fseek(f, save, SEEK_SET) != 0) { fclose(f); return 0; }
    }

    for (uint32_t i = 0; i < file_count; i++) {
        uint32_t sl = 0;
        if (!frd_u32(f, &sl) || sl == 0 || sl > 4096u) break;
        char name[4097];
        if (fread(name, 1, sl, f) != sl) break;
        name[sl] = 0;   /* names may be NUL-padded; C string stops at the first NUL */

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

        if (cb(ctx, name, (version >= 2) ? (file_base + ofs) : ofs, size, flags)) break;
    }
    fclose(f);
    return 1;
}

static const char *pck_strip_res(const char *name) {
    return strncmp(name, "res://", 6) == 0 ? name + 6 : name;
}

/* Content-based engine detection. The header's engine version can't be trusted:
   third-party repackers stamp whatever they like (e.g. a Godot 3 game repacked with a
   4.x header). The project layout can: Godot 3 keeps imports as res://.import/...stex,
   Godot 4 as res://.godot/imported/...ctex. */
typedef struct { int g3, g4; } pck_major_probe;

static int pck_major_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    (void)ofs; (void)size; (void)flags;
    pck_major_probe *p = (pck_major_probe *)ctx;
    const char *n = pck_strip_res(name);
    if (strncmp(n, ".import/", 8) == 0 || ends_with_ci(n, ".stex") || ends_with_ci(n, ".scn.converted.res"))
        p->g3++;
    else if (strncmp(n, ".godot/", 7) == 0 || ends_with_ci(n, ".ctex") || ends_with_ci(n, ".uid"))
        p->g4++;
    return (p->g3 + p->g4) >= 64;   /* plenty of evidence; stop early on huge packs */
}

/* Godot engine major (3 or 4) of a .pck: from its contents when they're conclusive,
   otherwise from the header. Returns 0 if unreadable. */
static int detect_godot_pck_major(const char *path) {
    pck_major_probe probe = { 0, 0 };
    uint32_t hdr_major = 0;
    if (!godot_pck_walk(path, pck_major_cb, &probe, &hdr_major))
        return 0;

    int content = (probe.g3 > probe.g4) ? 3 : (probe.g4 > probe.g3) ? 4 : 0;
    int header  = (hdr_major == 3 || hdr_major == 4) ? (int)hdr_major : (hdr_major > 4 ? 4 : 0);
    if (content && header && content != header)
        printf("[picker] %s: header says Godot %d but contents are Godot %d -> using %d\n",
               path, header, content, content);
    if (content) return content;
    if (header)  return header;
    return 3;
}

/* Godot C#/.NET games: the export carries the .cs script resources and, from Godot 4
   on, the assemblies under .godot/mono/ (Android exports put the whole class
   library there). Running them needs a .NET runtime in the engine. */
static int name_is_csharp(const char *n) {
    return ends_with_ci(n, ".cs") || strncmp(n, ".godot/mono/", 12) == 0 || strncmp(n, ".mono/", 6) == 0;
}

static int pck_csharp_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    (void)ofs; (void)size;
    if (!(flags & GPCK_FILE_REMOVAL) && name_is_csharp(pck_strip_res(name))) {
        *(int *)ctx = 1;
        return 1;
    }
    return 0;
}

static int godot_pck_is_csharp(const char *path) {
    int found = 0;
    godot_pck_walk(path, pck_csharp_cb, &found, NULL);
    return found;
}

static int godot_apk_is_csharp(zipf *z) {
    for (int i = 0; i < z->count; i++) {
        const char *n = z->entries[i].name;
        if (strncmp(n, "assets/", 7) == 0 && name_is_csharp(n + 7)) return 1;
    }
    return 0;
}

/* Extract the project icon (any entry whose path ends in "icon.png") from a Godot
   .pck for the grid tile. Encrypted packs or any parse anomaly return NULL (caller
   draws a placeholder). Returns malloc'd PNG bytes; caller frees. */
typedef struct { uint64_t ofs, size; int found; } pck_icon_probe;

static uint8_t *pck_read_range(const char *path, uint64_t ofs, uint64_t size) {
    if (size == 0 || size > 8u * 1024u * 1024u) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = (uint8_t *)malloc(size + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fseek(f, (long)ofs, SEEK_SET) != 0 || fread(buf, 1, size, f) != size) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    buf[size] = 0;   /* lets text formats (project.godot, .svg) be searched as strings */
    return buf;
}

static const uint8_t *mem_find(const uint8_t *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hlen < nlen) return NULL;
    for (size_t i = 0; i + nlen <= hlen; i++)
        if (hay[i] == (uint8_t)needle[0] && memcmp(hay + i, needle, nlen) == 0) return hay + i;
    return NULL;
}

/* Image kinds IMG_Load_RW decodes here (the picker's SDL_image has PNG, JPEG, WebP, SVG). */
enum { IMGK_NONE = 0, IMGK_RASTER, IMGK_SVG };
static int image_kind(const uint8_t *d, uint64_t n) {
    if (n >= 8 && memcmp(d, "\x89PNG", 4) == 0) return IMGK_RASTER;
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return IMGK_RASTER;
    if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) return IMGK_RASTER;
    if (mem_find(d, n < 4096 ? n : 4096, "<svg")) return IMGK_SVG;
    return IMGK_NONE;
}

/* Lossless PNG/WebP payload of an imported texture: Godot 4 .ctex ("GST2") or
   Godot 3 .stex ("GDST"). VRAM-compressed (S3TC/ETC/Basis) imports return NULL.
   On success returns a pointer into buf and the payload length. */
static const uint8_t *imported_tex_payload(const uint8_t *b, uint64_t n, uint32_t *out_len) {
    uint64_t at = 0;
    if (n >= 60 && memcmp(b, "GST2", 4) == 0) {
        /* 36-byte header, then Image: data_format u32 (1 PNG, 2 WebP), w u16, h u16,
           mipmaps u32, format u32, then for PNG/WebP: size u32 + bytes. */
        uint32_t data_format; memcpy(&data_format, b + 36, 4);
        if (data_format != 1 && data_format != 2) return NULL;
        at = 52;
    } else if (n >= 28 && memcmp(b, "GDST", 4) == 0) {
        /* w,wc,h,hc u16, flags u32, format u32 (bit 20 PNG, bit 21 WebP), mipmaps u32,
           then size u32 + bytes. */
        uint32_t fmt; memcpy(&fmt, b + 16, 4);
        if (!(fmt & ((1u << 20) | (1u << 21)))) return NULL;
        at = 24;
    } else {
        return NULL;
    }
    uint32_t sz; memcpy(&sz, b + at, 4);
    if (sz == 0 || at + 4 + sz > n) return NULL;
    if (image_kind(b + at + 4, sz) != IMGK_RASTER) return NULL;
    *out_len = sz;
    return b + at + 4;
}

/* Pass 1: project settings + the legacy "*icon.png" fallback. */
typedef struct {
    pck_icon_probe legacy;
    uint64_t cfg_ofs, cfg_size; int cfg_found, cfg_binary;
    char imp_icon[300]; int imp_icon_depth;   /* shallowest "*icon.png" with a .import, not in addons/ */
    char app_icon[300]; int app_icon_rank;    /* exported-app icon (androidicon*, appleicon*, ...) */
} pck_cfg_probe;

/* Basename contains an app-store icon name; higher rank = usually larger image. */
static int app_icon_rank(const char *n) {
    const char *b = strrchr(n, '/');
    b = b ? b + 1 : n;
    char low[128];
    size_t i = 0;
    for (; b[i] && i < sizeof low - 1; i++) low[i] = (char)((b[i] >= 'A' && b[i] <= 'Z') ? b[i] + 32 : b[i]);
    low[i] = 0;
    if (strstr(low, "appleicon") || strstr(low, "apple_icon") || strstr(low, "ios_icon")) return 3;
    if (strstr(low, "androidicon") || strstr(low, "android_icon")) return 2;
    if (strstr(low, "appicon") || strstr(low, "app_icon")) return 1;
    return 0;
}

static int path_depth(const char *s) {
    int d = 0;
    for (; *s; s++) d += (*s == '/');
    return d;
}

static int pck_cfg_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    pck_cfg_probe *p = (pck_cfg_probe *)ctx;
    if (flags & (GPCK_FILE_REMOVAL | GPCK_FILE_ENCRYPTED)) return 0;
    const char *n = pck_strip_res(name);
    if (!p->legacy.found && ends_with_ci(n, "icon.png")) {
        p->legacy.ofs = ofs; p->legacy.size = size; p->legacy.found = 1;
    }
    if (ends_with_ci(n, ".png.import") && strncmp(n, "addons/", 7) != 0) {
        int rank = app_icon_rank(n);
        if (rank > p->app_icon_rank) {
            size_t l = strlen(n) - 7;
            if (l < sizeof p->app_icon) {
                memcpy(p->app_icon, n, l);
                p->app_icon[l] = 0;
                p->app_icon_rank = rank;
            }
        }
    }
    if (ends_with_ci(n, "/icon.png.import") && strncmp(n, "addons/", 7) != 0 &&
        (!p->imp_icon[0] || path_depth(n) < p->imp_icon_depth)) {
        size_t l = strlen(n) - 7;   /* drop ".import" */
        if (l < sizeof p->imp_icon) {
            memcpy(p->imp_icon, n, l);
            p->imp_icon[l] = 0;
            p->imp_icon_depth = path_depth(n);
        }
    }
    int bin = strcmp(n, "project.binary") == 0;
    if ((bin || strcmp(n, "project.godot") == 0) && !(p->cfg_found && p->cfg_binary)) {
        p->cfg_ofs = ofs; p->cfg_size = size; p->cfg_found = 1; p->cfg_binary = bin;
    }
    return 0;
}

/* application/config/icon from project.binary (ECFG: key, u32 len, Variant STRING =
   type 4 + u32 len + bytes) or a text project.godot. "" if unset. */
static void pck_config_icon(const uint8_t *d, uint64_t n, int binary, char *out, size_t outsz) {
    out[0] = 0;
    const char *key = "application/config/icon";
    const uint8_t *k = mem_find(d, n, key);
    if (!k) return;
    if (binary) {
        uint64_t at = (uint64_t)(k - d) + strlen(key);
        uint32_t vlen, type, slen;
        if (at + 12 > n) return;
        memcpy(&vlen, d + at, 4); memcpy(&type, d + at + 4, 4); memcpy(&slen, d + at + 8, 4);
        if (type != 4 || slen == 0 || slen >= outsz || at + 12 + slen > n) return;
        memcpy(out, d + at + 12, slen);
        out[slen] = 0;
    } else {
        const uint8_t *q = (const uint8_t *)strchr((const char *)k, '"');
        if (!q) return;
        const char *e = strchr((const char *)q + 1, '"');
        if (!e || (size_t)(e - (const char *)q - 1) >= outsz) return;
        memcpy(out, q + 1, e - (const char *)q - 1);
        out[e - (const char *)q - 1] = 0;
    }
    const char *s = pck_strip_res(out);   /* keep entries comparable with pck_strip_res names */
    if (s != out) memmove(out, s, strlen(s) + 1);
}

/* Pass 2: the configured icon's own file, and its imported textures. */
#define PCK_ICON_MAX_IMPORTS 6
typedef struct {
    const char *want;             /* icon path, without res:// */
    char imp_prefix[300];         /* ".godot/imported/<basename>-" (4.x) */
    char imp_prefix3[300];        /* ".import/<basename>-" (3.x) */
    char want_import[300];        /* "<want>.import": names its exact imported textures */
    uint64_t raw_ofs, raw_size; int raw_found;
    uint64_t remap_ofs, remap_size; int remap_found;
    uint64_t imp_ofs[PCK_ICON_MAX_IMPORTS], imp_size[PCK_ICON_MAX_IMPORTS]; int imp_count;
} pck_target_probe;

/* Pass 3: the imported textures named by the .import remap file. */
typedef struct {
    char paths[PCK_ICON_MAX_IMPORTS][300]; int count;
    uint64_t ofs[PCK_ICON_MAX_IMPORTS], size[PCK_ICON_MAX_IMPORTS]; int found[PCK_ICON_MAX_IMPORTS];
} pck_remap_probe;

static int pck_remap_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    pck_remap_probe *p = (pck_remap_probe *)ctx;
    if (flags & (GPCK_FILE_REMOVAL | GPCK_FILE_ENCRYPTED)) return 0;
    const char *n = pck_strip_res(name);
    for (int i = 0; i < p->count; i++)
        if (!p->found[i] && strcmp(n, p->paths[i]) == 0) { p->ofs[i] = ofs; p->size[i] = size; p->found[i] = 1; }
    return 0;
}

/* Collect every path*="res://..." value of a .import file ([remap] path=, path.s3tc=, ...). */
static void parse_import_paths(const char *txt, pck_remap_probe *p) {
    const char *s = txt;
    while ((s = strstr(s, "path")) != NULL && p->count < PCK_ICON_MAX_IMPORTS) {
        int line_start = (s == txt) || s[-1] == '\n';
        const char *q = strchr(s, '=');
        const char *nl = strchr(s, '\n');
        if (line_start && q && (!nl || q < nl) && q[1] == '"') {
            const char *e = strchr(q + 2, '"');
            if (e && (size_t)(e - q - 2) < sizeof p->paths[0]) {
                char tmp[300];
                memcpy(tmp, q + 2, e - q - 2);
                tmp[e - q - 2] = 0;
                snprintf(p->paths[p->count++], sizeof p->paths[0], "%s", pck_strip_res(tmp));
            }
        }
        s += 4;
    }
}

static int pck_target_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    pck_target_probe *p = (pck_target_probe *)ctx;
    if (flags & (GPCK_FILE_REMOVAL | GPCK_FILE_ENCRYPTED)) return 0;
    const char *n = pck_strip_res(name);
    if (!p->raw_found && strcmp(n, p->want) == 0) {
        p->raw_ofs = ofs; p->raw_size = size; p->raw_found = 1;
    } else if (!p->remap_found && strcmp(n, p->want_import) == 0) {
        p->remap_ofs = ofs; p->remap_size = size; p->remap_found = 1;
    } else if (p->imp_count < PCK_ICON_MAX_IMPORTS &&
               ((p->imp_prefix[0] && strncmp(n, p->imp_prefix, strlen(p->imp_prefix)) == 0) ||
                (p->imp_prefix3[0] && strncmp(n, p->imp_prefix3, strlen(p->imp_prefix3)) == 0))) {
        p->imp_ofs[p->imp_count] = ofs; p->imp_size[p->imp_count] = size; p->imp_count++;
    }
    return 0;
}

/* Returns malloc'd image bytes (PNG/JPEG/WebP/SVG) of the icon at `want`, or NULL.
   by_name: if `want` has no .import remap, accept any imported texture with the same
   file name (only for the configured icon; for guessed names that would pick up an
   addon's icon.png). */
static uint8_t *pck_icon_for_path(const char *path, const char *want, int by_name, uint32_t *out_len) {
    pck_target_probe t;
    memset(&t, 0, sizeof t);
    t.want = want;
    snprintf(t.want_import, sizeof t.want_import, "%s.import", want);
    if (by_name) {
        const char *base = strrchr(want, '/');
        base = base ? base + 1 : want;
        snprintf(t.imp_prefix, sizeof t.imp_prefix, ".godot/imported/%s-", base);
        snprintf(t.imp_prefix3, sizeof t.imp_prefix3, ".import/%s-", base);
    }
    if (!godot_pck_walk(path, pck_target_cb, &t, NULL)) return NULL;

    if (t.remap_found) {
        /* Exact imported textures from the remap replace the by-name guesses. */
        pck_remap_probe r;
        memset(&r, 0, sizeof r);
        uint8_t *txt = pck_read_range(path, t.remap_ofs, t.remap_size);
        if (txt) { parse_import_paths((const char *)txt, &r); free(txt); }
        t.imp_count = 0;
        if (r.count > 0 && godot_pck_walk(path, pck_remap_cb, &r, NULL)) {
            for (int i = 0; i < r.count; i++)
                if (r.found[i]) { t.imp_ofs[t.imp_count] = r.ofs[i]; t.imp_size[t.imp_count] = r.size[i]; t.imp_count++; }
        }
    }

    uint8_t *svg = NULL; uint32_t svg_len = 0;
    if (t.raw_found) {
        uint8_t *b = pck_read_range(path, t.raw_ofs, t.raw_size);
        int k = b ? image_kind(b, t.raw_size) : IMGK_NONE;
        if (k == IMGK_RASTER) { *out_len = (uint32_t)t.raw_size; return b; }
        if (k == IMGK_SVG) { svg = b; svg_len = (uint32_t)t.raw_size; }   /* last resort */
        else free(b);
    }
    /* Godot's own rasterised import beats rendering the SVG here; the largest lossless
       one is the full-size icon (others are e.g. 16x16 editor variants). */
    uint8_t *best = NULL; uint32_t best_len = 0;
    for (int i = 0; i < t.imp_count; i++) {
        uint8_t *b = pck_read_range(path, t.imp_ofs[i], t.imp_size[i]);
        if (!b) continue;
        uint32_t plen = 0;
        const uint8_t *pl = imported_tex_payload(b, t.imp_size[i], &plen);
        if (pl && plen > best_len) {
            uint8_t *c = (uint8_t *)malloc(plen);
            if (c) { memcpy(c, pl, plen); free(best); best = c; best_len = plen; }
        }
        free(b);
    }
    if (best) { free(svg); *out_len = best_len; return best; }
    if (svg) { *out_len = svg_len; return svg; }
    return NULL;
}

/* Project icon of a Godot .pck: the image set as application/config/icon (its source
   file if exported, else its imported .ctex/.stex), else the first "*icon.png" entry,
   else an imported icon.png/icon.svg texture. */
static uint8_t *godot_pck_extract_icon(const char *path, uint32_t *out_len) {
    pck_cfg_probe probe;
    memset(&probe, 0, sizeof probe);
    if (!godot_pck_walk(path, pck_cfg_cb, &probe, NULL)) return NULL;

    if (probe.cfg_found) {
        uint8_t *cfg = pck_read_range(path, probe.cfg_ofs, probe.cfg_size);
        char want[256];
        want[0] = 0;
        if (cfg) pck_config_icon(cfg, probe.cfg_size, probe.cfg_binary, want, sizeof want);
        free(cfg);
        if (want[0]) {
            uint8_t *img = pck_icon_for_path(path, want, 1, out_len);
            if (img) return img;
        }
    }
    if (probe.legacy.found) {
        uint8_t *b = pck_read_range(path, probe.legacy.ofs, probe.legacy.size);
        if (b && image_kind(b, probe.legacy.size) == IMGK_RASTER) { *out_len = (uint32_t)probe.legacy.size; return b; }
        free(b);
    }
    uint8_t *img = pck_icon_for_path(path, "icon.png", 0, out_len);
    if (!img) img = pck_icon_for_path(path, "icon.svg", 0, out_len);
    if (!img && probe.imp_icon[0]) img = pck_icon_for_path(path, probe.imp_icon, 0, out_len);
    if (!img && probe.app_icon[0]) img = pck_icon_for_path(path, probe.app_icon, 0, out_len);
    return img;
}

/* The project's own application/config/icon path (without res://), "" if none. */
static void godot_pck_config_icon_path(const char *path, char *out, size_t outsz) {
    out[0] = 0;
    pck_cfg_probe probe;
    memset(&probe, 0, sizeof probe);
    if (!godot_pck_walk(path, pck_cfg_cb, &probe, NULL) || !probe.cfg_found) return;
    uint8_t *cfg = pck_read_range(path, probe.cfg_ofs, probe.cfg_size);
    if (cfg) pck_config_icon(cfg, probe.cfg_size, probe.cfg_binary, out, outsz);
    free(cfg);
}

/* Icon choices for the Game settings "Icon" row: every image in the pack (source
   file or imported one, by its source path) whose file name suggests an icon or logo.
   The project's configured icon comes first, addons last. */
#define PCK_ICON_CHOICES_MAX 64
typedef struct { char path[PCK_ICON_CHOICES_MAX][256]; int count; } pck_icon_choices;

static int image_ext(const char *n) {
    return ends_with_ci(n, ".png") || ends_with_ci(n, ".jpg") || ends_with_ci(n, ".jpeg") ||
           ends_with_ci(n, ".webp") || ends_with_ci(n, ".svg");
}

static int icon_like_name(const char *n) {
    const char *b = strrchr(n, '/');
    b = b ? b + 1 : n;
    static const char *const words[] = { "icon", "logo", "splash", "cover", "banner", "capsule", "title" };
    for (size_t w = 0; w < sizeof words / sizeof *words; w++) {
        size_t wl = strlen(words[w]);
        for (const char *s = b; *s; s++)
            if (strncasecmp(s, words[w], wl) == 0) return 1;
    }
    return 0;
}

static int pck_choices_cb(void *ctx, const char *name, uint64_t ofs, uint64_t size, uint32_t flags) {
    (void)ofs; (void)size;
    pck_icon_choices *c = (pck_icon_choices *)ctx;
    if (flags & (GPCK_FILE_REMOVAL | GPCK_FILE_ENCRYPTED)) return 0;
    if (c->count >= PCK_ICON_CHOICES_MAX) return 1;
    const char *n = pck_strip_res(name);
    if (strncmp(n, ".godot/", 7) == 0 || strncmp(n, ".import/", 8) == 0) return 0;
    char src[256];
    size_t l = strlen(n);
    if (ends_with_ci(n, ".import")) l -= 7;
    if (l >= sizeof src) return 0;
    memcpy(src, n, l);
    src[l] = 0;
    if (!image_ext(src) || !icon_like_name(src)) return 0;
    for (int i = 0; i < c->count; i++)
        if (strcmp(c->path[i], src) == 0) return 0;
    snprintf(c->path[c->count++], sizeof c->path[0], "%s", src);
    return 0;
}

static const char *s_choices_first;   /* qsort context: the configured icon */
static int choices_cmp(const void *a, const void *b) {
    const char *x = (const char *)a, *y = (const char *)b;
    int fx = s_choices_first && strcmp(x, s_choices_first) == 0, fy = s_choices_first && strcmp(y, s_choices_first) == 0;
    if (fx != fy) return fy - fx;
    int ax = strncmp(x, "addons/", 7) == 0, ay = strncmp(y, "addons/", 7) == 0;
    if (ax != ay) return ax - ay;
    return strcasecmp(x, y);
}

static void godot_pck_icon_choices(const char *path, pck_icon_choices *c) {
    memset(c, 0, sizeof *c);
    godot_pck_walk(path, pck_choices_cb, c, NULL);
    char cfg_icon[256];
    godot_pck_config_icon_path(path, cfg_icon, sizeof cfg_icon);
    s_choices_first = cfg_icon[0] ? cfg_icon : NULL;
    qsort(c->path, c->count, sizeof c->path[0], choices_cmp);
    s_choices_first = NULL;
}

/* "icon = <path in pack>" from "<game file>.settings" (chosen in Game settings). */
static void settings_icon_override(const char *game_path, char *out, size_t outsz) {
    out[0] = 0;
    char sp[700];
    snprintf(sp, sizeof sp, "%s.settings", game_path);
    FILE *f = fopen(sp, "r");
    if (!f) return;
    char line[400];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (strncasecmp(s, "icon", 4) != 0) continue;
        s += 4;
        while (*s == ' ' || *s == '\t') s++;
        if (*s != '=') continue;
        s++;
        while (*s == ' ' || *s == '\t') s++;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        snprintf(out, outsz, "%s", pck_strip_res(s));
        break;
    }
    fclose(f);
}

/* Grid icon of a Godot pck game: the Game settings choice if any, else automatic. */
static uint8_t *godot_pck_icon_with_override(const char *path, uint32_t *out_len) {
    char ov[256];
    settings_icon_override(path, ov, sizeof ov);
    if (ov[0]) {
        uint8_t *img = pck_icon_for_path(path, ov, 1, out_len);
        if (img) return img;
    }
    return godot_pck_extract_icon(path, out_len);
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
#define CACHE_VERSION 6u   /* v2: caches Godot .pck icons; v3: Godot major detected from pck contents; v4: C# flag; v5: icon from application/config/icon (+ imported .ctex, WebP/SVG); v6: app-icon fallback */

typedef struct {
    char    *path;
    uint64_t size;
    uint64_t mtime;
    char     title[256];
    char     kind[8];
    char     engine[8];
    char     root[288];
    int      godot_major;
    int      csharp;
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
        uint32_t cs;
        if (!rd_u32(&b, &cs)) break;
        r->csharp = (int)cs;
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
    r->csharp = g->csharp;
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
        wr_u32(f, (uint32_t)r->csharp);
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

/* Enabled = the matching engine loader is present on the SD card (and, for Godot
   C# games, a .NET runtime -- not yet, so those stay disabled; see game_is_csharp). */
static int engine_enabled(const char *engine, int godot_major) {
    if (strcmp(engine, "godot") == 0)
        return godot_major >= 4 ? GODOT4_FOUND : GODOT3_FOUND;
    return RENPY_FOUND;
}

static int game_can_run(const game_entry *g) {
    return engine_enabled(g->engine, g->godot_major) && (!g->csharp || csharp_enabled(g->godot_major));
}

static int scan_games(game_entry *games, int max, SDL_Renderer *ren,
                      TTF_Font *big, TTF_Font *small) {
    /* Logo behind the loading text (drawn at 50% opacity); reuse splash.png. */
    SDL_Texture *logo = IMG_LoadTexture(ren, "romfs:/Contents/splash.png");

    /* Load last run's metadata cache for lookups, and build a fresh one to save.
       Rebuilding (rather than mutating) prunes entries for games that were removed. */
    meta_cache old_cache, new_cache;
    cache_load(&old_cache, g_cache_path);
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
                g.csharp      = hit->csharp;
                g.icon        = tex_from_png(ren, hit->icon_png, hit->icon_len);
                g.enabled     = g.csharp ? csharp_enabled(g.godot_major) : engine_enabled(g.engine, g.godot_major);
                cache_put(&new_cache, g.path, fsize, fmtime, &g, hit->icon_png, hit->icon_len);
                games[n++] = g;
                cache_hits++;
                continue;
            }
            cache_parsed++;

            if (strcmp(engine, "godot") == 0 && ends_with_ci(fn, ".apk")) {
                /* Godot Android export, launched as-is (--main-pack <game>.apk). */
                zipf z;
                if (!zip_open(&z, g.path)) { printf("[picker] not a zip: %s\n", fn); continue; }
                int major = detect_godot_apk_major(&z);
                if (!major) {
                    printf("[picker] not a Godot APK (no assets/project.binary): %s\n", fn);
                    zip_close(&z);
                    continue;
                }
                strcpy(g.kind, major >= 4 ? "apk4" : "apk3");
                g.godot_major = major;
                g.csharp = godot_apk_is_csharp(&z);
                g.enabled = g.csharp ? csharp_enabled(major) : engine_enabled(g.engine, major);
                snprintf(g.title, sizeof g.title, "%s", fn);
                char *dot = strrchr(g.title, '.');
                if (dot) *dot = 0;
                uint32_t gicon_len = 0;
                uint8_t *gicon_png = godot_apk_extract_icon(&z, &gicon_len);
                zip_close(&z);
                g.icon = tex_from_png(ren, gicon_png, gicon_len);
                cache_put(&new_cache, g.path, fsize, fmtime, &g, gicon_png, gicon_len);
                free(gicon_png);
                games[n++] = g;
                printf("[picker] godot %d APK: '%s' -> %s (icon=%s%s)\n",
                       major, g.title, g.path, g.icon ? "yes" : "placeholder", g.csharp ? ", C#" : "");
                continue;
            }

            if (strcmp(engine, "godot") == 0) {
                int major = detect_godot_pck_major(g.path);
                if (major != 3 && major != 4) {
                    printf("[picker] not a Godot pck (or unknown version): %s\n", fn);
                    continue;
                }
                strcpy(g.kind, major >= 4 ? "pck4" : "pck3");
                g.godot_major = major;
                g.csharp = godot_pck_is_csharp(g.path);
				g.enabled = g.csharp ? csharp_enabled(major) : engine_enabled(g.engine, major);
                snprintf(g.title, sizeof g.title, "%s", fn);
                char *dot = strrchr(g.title, '.');
                if (dot) *dot = 0;
                uint32_t gicon_len = 0;
                uint8_t *gicon_png = godot_pck_extract_icon(g.path, &gicon_len);
                g.icon = tex_from_png(ren, gicon_png, gicon_len);
                cache_put(&new_cache, g.path, fsize, fmtime, &g, gicon_png, gicon_len);
                free(gicon_png);
                games[n++] = g;
                printf("[picker] godot %d game: '%s' -> %s (icon=%s%s)\n",
                       major, g.title, g.path, g.icon ? "yes" : "placeholder", g.csharp ? ", C#" : "");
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

    /* Icons chosen in Game settings ("icon = ..." in <game>.settings) replace the
       automatic one. Not cached: the cache keeps the automatic icon, so clearing
       the choice brings it back without a rescan. */
    for (int i = 0; i < n; i++) {
        if (strncmp(games[i].kind, "pck", 3) != 0) continue;
        char ov[256];
        settings_icon_override(games[i].path, ov, sizeof ov);
        if (!ov[0]) continue;
        uint32_t len = 0;
        uint8_t *img = pck_icon_for_path(games[i].path, ov, 1, &len);
        SDL_Texture *t = img ? tex_from_png(ren, img, len) : NULL;
        free(img);
        if (t) {
            if (games[i].icon) SDL_DestroyTexture(games[i].icon);
            games[i].icon = t;
        }
    }

    /* Persist the freshly-built cache for next boot, then release both. */
    cache_save(&new_cache, g_cache_path);
    printf("[picker] metadata cache: %d hit(s), %d parsed, %d saved -> %s\n",
           cache_hits, cache_parsed, new_cache.count, g_cache_path);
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
static void picker_log(const char *p_fmt, ...);

static void picker_apply_update(void);   /* updater.h */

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

/* Startup log (sdmc:/switch/game_picker.log, rewritten each run): printf only
   reaches nxlink, so an early exit launched from the HOME menu left no trace. */
static void picker_log(const char *p_fmt, ...) {
    static int first = 1;
    FILE *f = fopen("sdmc:/switch/game_picker.log", first ? "w" : "a");
    first = 0;
    if (!f) return;
    va_list ap;
    va_start(ap, p_fmt);
    vfprintf(f, p_fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

void userAppExit(void) {
    deinit_nxlink();
    romfsExit();
    nsExit();
}

static const char *g_self_path;    /* this .nro (argv[0]), for the updater */

int main(int argc, char* argv[]) {
    g_self_path = argc > 0 ? argv[0] : NULL;
	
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
    picker_log("Game Picker " LOADER_VERSION " starting (argv[0]=%s, romfs %s)", argc > 0 && argv[0] ? argv[0] : "?", R_SUCCEEDED(rc_romfs) ? "ok" : "FAILED");

    /* The account to run games as. From hbmenu (title takeover) the system's
       "Who is using the software?" prompt has already picked one; a HOME-menu
       icon (forwarder) usually starts without that prompt, so there is no
       preselected user and the picker used to quit silently. Fall back to the
       only user, then to the system user selector. */
    Result rc = accountInitialize(AccountServiceType_Application);
    if (R_SUCCEEDED(rc)) {
        Result rp = accountGetPreselectedUser(&userID);
        picker_log("preselected user: rc=0x%x %s", rp, accountUidIsValid(&userID) ? "valid" : "none");
        if (!accountUidIsValid(&userID)) {
            Result rt = accountTrySelectUserWithoutInteraction(&userID, false);
            picker_log("single-user select: rc=0x%x %s", rt, accountUidIsValid(&userID) ? "valid" : "none");
        }
        if (!accountUidIsValid(&userID)) {
            /* Several users: the one who last opened an application (no prompt;
               the system user selector can't be shown this early - 2001-0114). */
            Result rl = accountGetLastOpenedUser(&userID);
            picker_log("last opened user: rc=0x%x %s", rl, accountUidIsValid(&userID) ? "valid" : "none");
        }
        if (!accountUidIsValid(&userID)) {
            AccountUid uids[ACC_USER_LIST_SIZE];
            s32 n = 0;
            Result ru = accountListAllUsers(uids, ACC_USER_LIST_SIZE, &n);
            if (R_SUCCEEDED(ru) && n > 0) {
                userID = uids[0];
            }
            picker_log("first user: rc=0x%x, %d user(s) %s", ru, (int)n, accountUidIsValid(&userID) ? "valid" : "none");
        }
        accountExit();
    } else {
        picker_log("accountInitialize failed: 0x%x", rc);
    }
    if (!accountUidIsValid(&userID)) {
        PselUserSelectionSettings psel;
        memset(&psel, 0, sizeof psel);
        Result rs = pselShowUserSelector(&userID, &psel);
        picker_log("user selector: rc=0x%x %s", rs, accountUidIsValid(&userID) ? "valid" : "none");
    }

    if (!accountUidIsValid(&userID)) {
        printf("No user selected. Game cannot start.\n");
        fflush(stdout);
        picker_log("no user selected: exiting");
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
    picker_log("user ok, starting the picker UI");
    int picked = game_picker_run();
    picker_log("picker returned: %s", picked == 2 ? "restart into the new version" : picked ? "game selected" : "no selection (exit)");

    if (picked == 2) {
        chdir("sdmc:/");
        romfsExit();               /* it keeps this .nro open, which couldn't be replaced then */
        picker_apply_update();
        appletLockExit();
        return 0;
    }
    if (picked) {
        const char *engine = getenv("SWITCH_GAME_ENGINE");
        const char *nro = RENPY_NRO;
        char arg[4096]; /* Roomy: deko3d launch repeats the NRO + long pck + .dksh paths. */

        /* The selection must travel on the COMMAND LINE: env vars set with setenv()
           do NOT survive envSetNextLoad (a fresh process is launched). Each engine's
           loader boots whatever its argv names — the Godot runtime via --main-pack,
           the Ren'Py loader via --archive/--kind/--root. argv[0] is the nro path. */
        if (engine && strcmp(engine, "godot") == 0) {
            const char *major = getenv("GODOT_SWITCH_ENGINE_MAJOR");
            int is_g4 = (major && atoi(major) >= 4);
            nro = is_g4 ? GODOT4_NRO : GODOT3_NRO;
            /* C# games run on the same engine; --switch-dotnet makes it reserve
               the .NET managed heap at startup (GDScript games keep it all). */
            const char *cs = getenv("GODOT_SWITCH_GAME_CSHARP");
            const int csharp_game = cs && atoi(cs);
            const char *pck = getenv("GODOT_SWITCH_GAME_PCK");

            /* Godot 4 boots on the deko3d RenderingDevice renderer by default. If a
               baked DKSH shader cache sits next to the game (<pck>.dksh sidecar, or
               a .god package that unpacked one there), pass it with --switch-dksh;
               without one, the engine compiles shaders on the Switch (glslang ->
               SPIRV-Cross -> uam, linked into deko3d=yes builds) and keeps them in
               its user://shader_cache, so only the first run of a game is slow. */
            char dksh[1024];
            int have_dksh = 0;
            if (is_g4 && pck && *pck) {
                snprintf(dksh, sizeof dksh, "%s.dksh", pck);
                struct stat ds;
                if (stat(dksh, &ds) == 0 && ds.st_size > 0) {
                    have_dksh = 1;
                } else if (ends_with_ci(pck, ".apk")) {
                    /* bake_game.sh bakes an APK as "<game>.pck.dksh" (it converts to
                       .pck first); the shaders are the same, so accept that too. */
                    snprintf(dksh, sizeof dksh, "%.*s.pck.dksh", (int)(strlen(pck) - 4), pck);
                    if (stat(dksh, &ds) == 0 && ds.st_size > 0) {
                        have_dksh = 1;
                    }
                }
            }
            /* From the game's settings, or the other one with L held (set by game_picker_run). */
            const char *renderer = getenv("GODOT_SWITCH_RENDERER");
            const int force_gl = renderer && !strcmp(renderer, "opengl");
            const int vulkan = is_g4 && renderer && !strcmp(renderer, "vulkan");

            /* Per-game "Compile shaders" setting (Game settings screen). */
            const char *shaders_env = getenv("GODOT_SWITCH_SHADERS");
            const char *shaders_arg = (shaders_env && !strcmp(shaders_env, "upfront")) ? " --switch-shaders=upfront" : "";

            if (vulkan) {
                /* No baked shaders: those are deko3d's. */
                snprintf(arg, sizeof arg,
                         "%s \"%s\" --main-pack \"%s\" --rendering-driver vulkan --rendering-method mobile",
                         nro, nro, pck ? pck : "");
            } else if (is_g4 && have_dksh && !force_gl) {
                /* Default: deko3d with the baked shaders. */
                snprintf(arg, sizeof arg,
                         "%s \"%s\" --main-pack \"%s\" --rendering-driver deko3d --rendering-method mobile --switch-dksh \"%s\"%s",
                         nro, nro, pck ? pck : "", dksh, shaders_arg);
            } else if (is_g4 && !force_gl) {
                /* deko3d, shaders compiled on device (first run of a game is slow). */
                printf("[picker] no %s.dksh shader cache -> deko3d compiles shaders on device\n", pck ? pck : "(pck)");
                snprintf(arg, sizeof arg,
                         "%s \"%s\" --main-pack \"%s\" --rendering-driver deko3d --rendering-method mobile%s",
                         nro, nro, pck ? pck : "", shaders_arg);
            } else if (is_g4) {
                /* OpenGL, requested with L. Pass both flags explicitly: the engine also
                   contains deko3d, and a project set to Mobile/Forward+ would otherwise
                   pick it. */
                snprintf(arg, sizeof arg,
                         "%s \"%s\" --main-pack \"%s\" --rendering-driver opengl3 --rendering-method gl_compatibility",
                         nro, nro, pck ? pck : "");
            } else if (!force_gl) {
                /* Godot 3: deko3d by default. Its shaders are compiled on the
                   Switch (cached in sdmc:/godot/shadercache), so no baked cache is
                   needed. Same CLI as Godot 4 (godot3-switch maps it). */
                snprintf(arg, sizeof arg,
                         "%s \"%s\" --main-pack \"%s\" --rendering-driver deko3d --rendering-method mobile",
                         nro, nro, pck ? pck : "");
            } else {
                /* Godot 3 with L held: the GLES3 renderer. */
                snprintf(arg, sizeof arg,
                         "%s \"%s\" --main-pack \"%s\" --rendering-driver opengl3 --rendering-method gl_compatibility",
                         nro, nro, pck ? pck : "");
            }
            /* A Godot patch pack next to the game ("<game>.pck.patch", e.g. a
               developer's QA patch) is mounted over it by the engine; the game
               file itself stays untouched. Before "extra", which may hold "--". */
            if (is_g4 && pck && *pck) {
                char patch[1024];
                struct stat ps;
                snprintf(patch, sizeof patch, "%s.patch", pck);
                if (stat(patch, &ps) == 0 && ps.st_size > 0) {
                    snprintf(arg + strlen(arg), sizeof arg - strlen(arg), " --switch-patch-pack \"%s\"", patch);
                    printf("[picker] patch pack: %s\n", patch);
                }
            }
            if (csharp_game)
                strncat(arg, " --switch-dotnet", sizeof arg - strlen(arg) - 1);
            /* "extra = ..." from <game>.settings (hand-edited), e.g. diagnostics. */
            const char *extra = getenv("GODOT_SWITCH_EXTRA_ARGS");
            if (extra && *extra) {
                strncat(arg, " ", sizeof arg - strlen(arg) - 1);
                strncat(arg, extra, sizeof arg - strlen(arg) - 1);
            }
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

        picker_log("launching %s", arg);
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

/* ---------------------------------------------------------------------------
   Per-game settings (Godot games). Y on a Godot game opens this screen.
   - Shader compiling (Godot 4): "<game file>.settings", read here at launch.
   - Controls: joypad -> keyboard keymap. Edits "<game file>.keymap" next to the
     game; both Godot runtimes read that file at boot (platform/switch/
     switch_keymap.*) and turn player 1's buttons into key presses, for games
     that only read the keyboard.
   Both plain text, so they can also be written by hand on a PC.
--------------------------------------------------------------------------- */

#define KM_INPUTS 24
#define KM_KEYLEN 24

/* Names as written in the file (physical Switch labels), then shown on screen. */
static const char *const km_input_names[KM_INPUTS] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus", "Minus",
    "Up", "Down", "Left", "Right", "LStick", "RStick",
    "LStickUp", "LStickDown", "LStickLeft", "LStickRight",
    "RStickUp", "RStickDown", "RStickLeft", "RStickRight",
};
static const char *const km_input_labels[KM_INPUTS] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-",
    "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "L stick click", "R stick click",
    "L stick Up", "L stick Down", "L stick Left", "L stick Right",
    "R stick Up", "R stick Down", "R stick Left", "R stick Right",
};

/* Godot key names valid in both Godot 3 and 4 ("Ctrl" is aliased in Godot 3).
   Look* (stick directions only) and Mouse* emulate a mouse: Godot 4 only. */
static const char *const km_keys[] = {
    "None", "LookUp", "LookDown", "LookLeft", "LookRight", "MouseLeft", "MouseRight", "MouseMiddle",
    "Up", "Down", "Left", "Right", "Enter", "Space", "Escape", "Tab", "Backspace",
    "Shift", "Ctrl", "Alt",
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
    "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12",
    "PageUp", "PageDown", "Home", "End", "Insert", "Delete",
    "Minus", "Equal", "Comma", "Period", "Slash", "Semicolon", "Apostrophe",
    "BracketLeft", "BracketRight", "BackSlash", "QuoteLeft", "Kp Enter",
};
#define KM_KEY_COUNT ((int)(sizeof km_keys / sizeof *km_keys))

typedef struct {
    int  enabled;               /* "enabled = yes" */
    int  joypad;                /* also send the normal joypad events */
    char key[KM_INPUTS][KM_KEYLEN];
} keymap_cfg;

/* Presets, in km_input_names order. */
typedef struct { const char *name; const char *keys[KM_INPUTS]; } km_preset;
static const km_preset km_presets[] = {
    { "Arrows + Z/X/C",
      { "Enter", "Escape", "X", "Z", "A", "S", "Shift", "C", "Escape", "Tab",
        "Up", "Down", "Left", "Right", "None", "None",
        "Up", "Down", "Left", "Right", "None", "None", "None", "None" } },
    { "WASD + Space",
      { "Space", "Escape", "E", "F", "Q", "R", "Shift", "Ctrl", "Escape", "Tab",
        "W", "S", "A", "D", "None", "None",
        "W", "S", "A", "D", "Up", "Down", "Left", "Right" } },
    { "WASD + mouse look",   /* PC first-person: right stick aims, ZR/ZL click (Godot 4).
                                B stays free: Escape (on +) releases the mouse in these games. */
      { "Space", "None", "E", "F", "Q", "R", "MouseRight", "MouseLeft", "Escape", "Tab",
        "W", "S", "A", "D", "Shift", "None",
        "W", "S", "A", "D", "LookUp", "LookDown", "LookLeft", "LookRight" } },
    { "Clear all",
      { "None", "None", "None", "None", "None", "None", "None", "None", "None", "None",
        "None", "None", "None", "None", "None", "None",
        "None", "None", "None", "None", "None", "None", "None", "None" } },
};
#define KM_PRESET_COUNT ((int)(sizeof km_presets / sizeof *km_presets))

static void keymap_path_for(const game_entry *g, char *out, size_t osz) {
    snprintf(out, osz, "%s.keymap", g->path);
}

static void keymap_defaults(keymap_cfg *c) {
    memset(c, 0, sizeof *c);
    c->enabled = 1;
    c->joypad = 1;
    for (int i = 0; i < KM_INPUTS; i++) snprintf(c->key[i], KM_KEYLEN, "None");
}

static char *km_trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static int km_truthy(const char *v) {
    return !strcasecmp(v, "yes") || !strcasecmp(v, "true") || !strcasecmp(v, "on") || !strcmp(v, "1");
}

/* Returns 1 if a keymap file existed. Unknown lines are ignored. */
static int keymap_load(const game_entry *g, keymap_cfg *c) {
    keymap_defaults(c);
    char path[700];
    keymap_path_for(g, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *name = km_trim(line), *value = km_trim(eq + 1);
        if (!strcasecmp(name, "enabled")) { c->enabled = km_truthy(value); continue; }
        if (!strcasecmp(name, "joypad"))  { c->joypad  = km_truthy(value); continue; }
        for (int i = 0; i < KM_INPUTS; i++) {
            if (!strcasecmp(name, km_input_names[i])) {
                snprintf(c->key[i], KM_KEYLEN, "%s", *value ? value : "None");
                break;
            }
        }
    }
    fclose(f);
    return 1;
}

static int keymap_save(const game_entry *g, const keymap_cfg *c) {
    char path[700];
    keymap_path_for(g, path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) {
        printf("[picker] can't write %s\n", path);
        return 0;
    }
    fprintf(f, "# Joypad -> keyboard keymap for this game (written by engine-picker).\n");
    fprintf(f, "# <Switch button> = <Godot key name>; godot.log lists the keys the game uses.\n");
    fprintf(f, "enabled = %s\n", c->enabled ? "yes" : "no");
    fprintf(f, "joypad = %s\n", c->joypad ? "yes" : "no");
    for (int i = 0; i < KM_INPUTS; i++)
        if (strcasecmp(c->key[i], "None") != 0)
            fprintf(f, "%s = %s\n", km_input_names[i], c->key[i]);
    fclose(f);
    printf("[picker] saved %s\n", path);
    return 1;
}

static int km_key_index(const char *k) {
    for (int i = 0; i < KM_KEY_COUNT; i++)
        if (!strcasecmp(km_keys[i], k)) return i;
    return -1; /* hand-written key not in the list: kept until changed */
}

static void km_step_key(char *k, int delta) {
    int i = km_key_index(k);
    if (i < 0) i = 0;
    i = (i + delta) % KM_KEY_COUNT;
    if (i < 0) i += KM_KEY_COUNT;
    snprintf(k, KM_KEYLEN, "%s", km_keys[i]);
}

#include "picker_config.h" /* settings for all games, order of the grid */

/* "<game file>.settings": launch options the picker passes to the engine. */
typedef struct {
    int renderer;          /* RENDERER_*: which renderer (and so which engine file) runs the game */
    int shaders_upfront;   /* Godot 4 deko3d: compile every material shader variant at once */
    int render_scale;      /* Godot 4: 3D render scale in percent (100 = full resolution) */
    int large_ui;          /* Godot 4: report a big screen, so games don't use a phone-sized interface (--switch-dpi=96) */
    int aa_off;            /* Godot 4: anti-aliasing (MSAA + FXAA/SMAA) forced off */
    int glow_off;          /* Godot 4: environment glow forced off */
    int hard_shadows;      /* Godot 4: soft-shadow filtering off (hard shadows) */
    int boost;             /* Godot 3 + 4: boost-profile CPU/GPU/memory clocks (--switch-clocks=boost) */
    int buttons_positional;/* Godot 3 + 4: Switch B = joypad "A" (SDL layout) instead of by label */
    int physics_30;        /* Godot 4: physics at 30 ticks/s, max 3 steps per frame (--switch-physics=30) */
    int jolt;              /* Godot 4: Jolt for 3D physics, whatever the game asks for (JOLT_ARG) */
    int sharpen;           /* Godot 4: image sharpening (FSR 1 RCAS), 0 off .. SHARPEN_LEVELS-1 */
    char extra[256];       /* "extra = ...": hand-written engine arguments, appended at launch */
    char icon[256];        /* "icon = <path in pack>": grid icon chosen in Game settings ("" = automatic) */
} game_settings;

/* Vulkan: Godot 4 only, if its engine has it. */
static int renderer_available(const game_entry *g, int r) {
    if (r == RENDERER_VULKAN) return g->godot_major >= 4 && godot4_has_vulkan();
    return r >= 0 && r < RENDERER_COUNT;
}

/* What a game starts with. L held: OpenGL instead, or deko3d if it would be OpenGL. */
static int renderer_for_launch(const game_entry *g, int setting, int l_held) {
    int r = renderer_available(g, setting) ? setting : RENDERER_DEFAULT;
    if (r == RENDERER_DEFAULT) r = g_cfg.renderer;
    if (!renderer_available(g, r)) r = RENDERER_DEKO3D;   /* e.g. Vulkan for all games, but this one is Godot 3 */
    if (l_held) r = r == RENDERER_OPENGL ? RENDERER_DEKO3D : RENDERER_OPENGL;
    return r;
}

/* "3D render scale" choices (percent). */
static const int render_scales[] = { 100, 90, 75, 66, 50 };
#define RENDER_SCALE_COUNT ((int)(sizeof render_scales / sizeof render_scales[0]))

static void render_scale_step(int *pct, int dir) {
    int i = 0;
    while (i < RENDER_SCALE_COUNT && render_scales[i] != *pct) i++;
    if (i == RENDER_SCALE_COUNT) i = 0;
    i = ((i + dir) % RENDER_SCALE_COUNT + RENDER_SCALE_COUNT) % RENDER_SCALE_COUNT;
    *pct = render_scales[i];
}

/* "Sharpening" levels: settings-file names and --switch-sharpen strengths. */
static const char *const sharpen_names[] = { "off", "low", "medium", "high" };
static const char *const sharpen_labels[] = { "Off", "Low", "Medium", "High" };
static const char *const sharpen_args[] = { "", "0.3", "0.6", "0.9" };
#define SHARPEN_LEVELS 4

/* "Physics engine: Jolt". */
#define JOLT_ARG "\"--switch-setting=physics/3d/physics_engine=Jolt Physics\""

static void settings_path_for(const game_entry *g, char *out, size_t osz) {
    snprintf(out, osz, "%s.settings", g->path);
}

static void settings_load(const game_entry *g, game_settings *s) {
    memset(s, 0, sizeof *s);
    s->render_scale = 100;
    char path[700];
    settings_path_for(g, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *name = km_trim(line), *value = km_trim(eq + 1);
        if (!strcasecmp(name, "renderer")) {
            for (int i = 0; i < RENDERER_COUNT; i++)
                if (!strcasecmp(value, renderer_names[i])) s->renderer = i;
        }
        else if (!strcasecmp(name, "shaders")) s->shaders_upfront = !strcasecmp(value, "upfront");
        else if (!strcasecmp(name, "render_scale")) {
            int v = atoi(value);
            s->render_scale = (v >= 25 && v <= 100) ? v : 100;
        }
        else if (!strcasecmp(name, "interface")) s->large_ui = !strcasecmp(value, "large");
        else if (!strcasecmp(name, "antialiasing")) s->aa_off = !strcasecmp(value, "off");
        else if (!strcasecmp(name, "glow")) s->glow_off = !strcasecmp(value, "off");
        else if (!strcasecmp(name, "shadows")) s->hard_shadows = !strcasecmp(value, "hard");
        else if (!strcasecmp(name, "clocks")) s->boost = !strcasecmp(value, "boost");
        else if (!strcasecmp(name, "buttons")) s->buttons_positional = !strcasecmp(value, "positional");
        else if (!strcasecmp(name, "physics")) s->physics_30 = atoi(value) == 30;
        else if (!strcasecmp(name, "physics_engine")) s->jolt = !strcasecmp(value, "jolt");
        else if (!strcasecmp(name, "sharpen")) {
            for (int i = 0; i < SHARPEN_LEVELS; i++)
                if (!strcasecmp(value, sharpen_names[i])) s->sharpen = i;
        }
        else if (!strcasecmp(name, "extra")) snprintf(s->extra, sizeof s->extra, "%s", value);
        else if (!strcasecmp(name, "icon")) snprintf(s->icon, sizeof s->icon, "%s", pck_strip_res(value));
    }
    fclose(f);
    /* Written by hand in "extra" before there was a row for it. */
    char *old = strstr(s->extra, JOLT_ARG);
    if (old) {
        s->jolt = 1;
        const char *rest = old + strlen(JOLT_ARG);
        while (*rest == ' ') rest++;
        memmove(old, rest, strlen(rest) + 1);
        for (size_t n = strlen(s->extra); n > 0 && s->extra[n - 1] == ' '; n--) s->extra[n - 1] = 0;
    }
}

static void settings_save(const game_entry *g, const game_settings *s) {
    char path[700];
    settings_path_for(g, path, sizeof path);
    if (s->renderer == RENDERER_DEFAULT && !s->shaders_upfront && s->render_scale == 100 && !s->large_ui && !s->aa_off && !s->glow_off && !s->hard_shadows && !s->boost && !s->buttons_positional && !s->physics_30 && !s->jolt && !s->sharpen && !s->extra[0] && !s->icon[0]) {   /* All defaults: no file. */
        remove(path);
        return;
    }
    FILE *f = fopen(path, "w");
    if (!f) {
        printf("[picker] can't write %s\n", path);
        return;
    }
    fprintf(f, "# Per-game launch settings (written by engine-picker).\n");
    fprintf(f, "# renderer = default | vulkan | deko3d | opengl   (vulkan: Godot 4 only)\n");
    fprintf(f, "renderer = %s\n", renderer_names[s->renderer]);
    fprintf(f, "# shaders = lazy | upfront   (Godot 4 deko3d: compile material shaders on first use, or all at once)\n");
    fprintf(f, "shaders = %s\n", s->shaders_upfront ? "upfront" : "lazy");
    fprintf(f, "# render_scale = 100 | 90 | 75 | 66 | 50   (Godot 4: 3D render scale in percent; UI stays sharp)\n");
    fprintf(f, "render_scale = %d\n", s->render_scale);
    fprintf(f, "# interface = automatic | large   (Godot 4: large = the layout for big screens; smaller text)\n");
    fprintf(f, "interface = %s\n", s->large_ui ? "large" : "automatic");
    fprintf(f, "# sharpen = off | low | medium | high   (Godot 4: FSR 1 image sharpening, like Ounce2NX's)\n");
    fprintf(f, "sharpen = %s\n", sharpen_names[s->sharpen]);
    fprintf(f, "# antialiasing / glow = default | off;  shadows = default | hard   (Godot 4 quality overrides)\n");
    fprintf(f, "antialiasing = %s\n", s->aa_off ? "off" : "default");
    fprintf(f, "glow = %s\n", s->glow_off ? "off" : "default");
    fprintf(f, "shadows = %s\n", s->hard_shadows ? "hard" : "default");
    fprintf(f, "# clocks = normal | boost   (Godot 3 + 4: performance mode, higher CPU/GPU/memory clocks)\n");
    fprintf(f, "clocks = %s\n", s->boost ? "boost" : "normal");
    fprintf(f, "# buttons = labels | positional   (labels: Switch A = the game's \"A\"; positional: Switch B, Xbox layout)\n");
    fprintf(f, "buttons = %s\n", s->buttons_positional ? "positional" : "labels");
    fprintf(f, "# physics = 60 | 30   (Godot 4: physics ticks per second; 30 halves physics CPU time)\n");
    fprintf(f, "physics = %d\n", s->physics_30 ? 30 : 60);
    fprintf(f, "# physics_engine = default | jolt   (Godot 4, 3D games: Jolt instead of the game's own choice)\n");
    fprintf(f, "physics_engine = %s\n", s->jolt ? "jolt" : "default");
    if (s->icon[0]) fprintf(f, "# icon = <image path inside the game's pack>   (picker grid icon; remove for automatic)\nicon = %s\n", s->icon);
    if (s->extra[0]) fprintf(f, "extra = %s\n", s->extra);
    else fprintf(f, "# extra = <engine arguments, e.g. --switch-debug-draw=unshaded>\n");
    fclose(f);
    printf("[picker] saved %s\n", path);
}

/* Rows: performance mode, the renderer, the Godot 4 graphics options, mapping on/off, joypad too, preset, then one per input. */
#include "keymap_detect.h"   /* suggestions from the game's own input map */

#define KM_ROW_PERF 0
#define KM_ROW_RENDERER 1
#define KM_ROW_BUTTONS 2
#define KM_ROW_SHADERS 3
#define KM_ROW_SCALE 4
#define KM_ROW_INTERFACE 5
#define KM_ROW_SHARPEN 6
#define KM_ROW_AA 7
#define KM_ROW_GLOW 8
#define KM_ROW_SHADOWS 9
#define KM_ROW_PHYSICS 10
#define KM_ROW_JOLT 11
#define KM_ROW_ICON 12
#define KM_ROW_ENABLED 13
#define KM_ROW_JOYPAD 14
#define KM_ROW_PRESET 15
#define KM_ROW_FIRST_INPUT 16
#define KM_ROWS (KM_ROW_FIRST_INPUT + KM_INPUTS)

/* Returns 1 if a changed grid icon choice was saved (caller reloads the tile). */
static int settings_screen(SDL_Renderer *ren, TTF_Font *big, TTF_Font *font, const game_entry *g) {
    keymap_cfg cfg, orig;
    const int existed = keymap_load(g, &cfg);
    orig = cfg;
    game_settings gs, gs_orig;
    settings_load(g, &gs);
    gs_orig = gs;
    const int is_g4 = g->godot_major >= 4;
    int sel = 0, preset = 0, scroll = 0;

    /* Grid icon choices (Godot .pck games): -1 = automatic, else an index into ch. */
    const int is_pck = strncmp(g->kind, "pck", 3) == 0;
    pck_icon_choices *ch = (pck_icon_choices *)calloc(1, sizeof *ch);
    int icon_idx = -1;
    if (ch && is_pck) {
        godot_pck_icon_choices(g->path, ch);
        if (gs.icon[0]) {
            for (int i = 0; i < ch->count; i++)
                if (strcmp(ch->path[i], gs.icon) == 0) icon_idx = i;
            if (icon_idx < 0 && ch->count < PCK_ICON_CHOICES_MAX) {   /* hand-written path: keep it */
                snprintf(ch->path[ch->count], sizeof ch->path[0], "%s", gs.icon);
                icon_idx = ch->count++;
            }
        }
    }
    const int n_icons = ch ? ch->count : 0;
    SDL_Texture *preview = NULL;
    int preview_idx = -2;   /* which choice `preview` shows; -2 = none loaded */

    /* What the game itself listens for (res://project.binary). */
    kmd_info *info = (kmd_info *)calloc(1, sizeof *info);
    char detected[KM_INPUTS][KM_KEYLEN];
    int det_mapped = 0, det_mouse = 0, det_joy = 0, det_wanted = 0;
    if (info && kmd_detect(g->path, g->godot_major, info)) {
        det_mapped = kmd_suggest(info, detected, &det_mouse, &det_joy);
        for (int i = 0; i < info->count; i++) det_wanted += kmd_wanted(&info->a[i]);
    }
    /* Godot 4: free right-stick directions become mouse look. 3D games read
       InputEventMouseMotion for the camera (input maps can't show that), and
       games that don't simply ignore it. */
    if (is_g4 && det_mapped > 0) {
        static const char *const look[4] = { "LookUp", "LookDown", "LookLeft", "LookRight" };
        for (int d = 0; d < 4; d++) {
            int idx = -1;
            for (int i = 0; i < KM_INPUTS; i++)
                if (!strcmp(km_input_names[i], (const char *[]){ "RStickUp", "RStickDown", "RStickLeft", "RStickRight" }[d])) idx = i;
            if (idx >= 0 && !strcasecmp(detected[idx], "None"))
                snprintf(detected[idx], KM_KEYLEN, "%s", look[d]);
        }
    }
    const int have_det = det_mapped > 0;
    const int n_presets = KM_PRESET_COUNT + have_det;
    /* No keymap yet: start from the suggestion (B saves it, - leaves without). */
    const int suggested = !existed && have_det;
    if (suggested) memcpy(cfg.key, detected, sizeof cfg.key);

    char info_line[200];
    if (!info || !info->ok)
        snprintf(info_line, sizeof info_line, "Couldn't read this game's input settings; pick a preset or set keys by hand.");
    else if (!det_wanted)
        snprintf(info_line, sizeof info_line, "All of this game's actions already work with a joypad%s.",
                 det_mouse ? " (mouse actions: tap the screen)" : "");
    else
        snprintf(info_line, sizeof info_line, "Game has %d keyboard-only action%s%s%s", det_wanted, det_wanted == 1 ? "" : "s",
                 det_mouse ? ", plus mouse ones (tap the screen)" : "",
                 suggested ? ". Suggested keys filled in: B saves." : ".");
    const int row_h = 30, list_top = HEADER_H + 64, list_bottom = SCREEN_H - FOOTER_H - 8;
    const int visible = (list_bottom - list_top) / row_h;

    SDL_Color white = { 235, 235, 235, 255 };
    SDL_Color dim   = { 150, 150, 150, 255 };
    SDL_Color accent = { 120, 190, 255, 255 };

    int running = 1, save = 0;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { running = 0; break; }
            if (ev.type != SDL_CONTROLLERBUTTONDOWN) continue;
            /* SDL uses positional names: physical B = _A, A = _B, Y = _X, X = _Y. */
            switch (ev.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_A:    save = 1; running = 0; break;   /* B: save + back */
                case SDL_CONTROLLER_BUTTON_BACK: save = 0; running = 0; break;   /* -: discard */
                case SDL_CONTROLLER_BUTTON_DPAD_UP:   sel = (sel + KM_ROWS - 1) % KM_ROWS; break;
                case SDL_CONTROLLER_BUTTON_DPAD_DOWN: sel = (sel + 1) % KM_ROWS; break;
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: {
                    int b = ev.cbutton.button;
                    int d = (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT) ? -1 : (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) ? 1
                          : (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) ? -10 : 10;
                    if (sel == KM_ROW_PERF) gs.boost = !gs.boost;
                    else if (sel == KM_ROW_RENDERER) {
                        int step = d > 0 ? 1 : RENDERER_COUNT - 1;
                        do gs.renderer = (gs.renderer + step) % RENDERER_COUNT; while (!renderer_available(g, gs.renderer));
                    }
                    else if (sel == KM_ROW_BUTTONS) gs.buttons_positional = !gs.buttons_positional;
                    else if (sel == KM_ROW_SHADERS) { if (is_g4) gs.shaders_upfront = !gs.shaders_upfront; }
                    else if (sel == KM_ROW_SCALE) { if (is_g4) render_scale_step(&gs.render_scale, d > 0 ? 1 : -1); }
                    else if (sel == KM_ROW_INTERFACE) { if (is_g4) gs.large_ui = !gs.large_ui; }
                    else if (sel == KM_ROW_SHARPEN) { if (is_g4) gs.sharpen = (gs.sharpen + (d > 0 ? 1 : SHARPEN_LEVELS - 1)) % SHARPEN_LEVELS; }
                    else if (sel == KM_ROW_AA) { if (is_g4) gs.aa_off = !gs.aa_off; }
                    else if (sel == KM_ROW_GLOW) { if (is_g4) gs.glow_off = !gs.glow_off; }
                    else if (sel == KM_ROW_SHADOWS) { if (is_g4) gs.hard_shadows = !gs.hard_shadows; }
                    else if (sel == KM_ROW_PHYSICS) { if (is_g4) gs.physics_30 = !gs.physics_30; }
                    else if (sel == KM_ROW_JOLT) { if (is_g4) gs.jolt = !gs.jolt; }
                    else if (sel == KM_ROW_ICON) {
                        if (is_pck && n_icons > 0) {
                            int step = d > 0 ? 1 : -1;
                            icon_idx = ((icon_idx + 1 + step) % (n_icons + 1) + (n_icons + 1)) % (n_icons + 1) - 1;
                        }
                    }
                    else if (sel == KM_ROW_ENABLED) cfg.enabled = !cfg.enabled;
                    else if (sel == KM_ROW_JOYPAD) cfg.joypad = !cfg.joypad;
                    else if (sel == KM_ROW_PRESET) preset = ((preset + (d > 0 ? 1 : -1)) % n_presets + n_presets) % n_presets;
                    else km_step_key(cfg.key[sel - KM_ROW_FIRST_INPUT], d);
                    break;
                }
                case SDL_CONTROLLER_BUTTON_B:    /* A: toggle / apply preset / next key */
                    if (sel == KM_ROW_PERF) gs.boost = !gs.boost;
                    else if (sel == KM_ROW_RENDERER) {
                        int step = 1;
                        do gs.renderer = (gs.renderer + step) % RENDERER_COUNT; while (!renderer_available(g, gs.renderer));
                    }
                    else if (sel == KM_ROW_BUTTONS) gs.buttons_positional = !gs.buttons_positional;
                    else if (sel == KM_ROW_SHADERS) { if (is_g4) gs.shaders_upfront = !gs.shaders_upfront; }
                    else if (sel == KM_ROW_SCALE) { if (is_g4) render_scale_step(&gs.render_scale, 1); }
                    else if (sel == KM_ROW_INTERFACE) { if (is_g4) gs.large_ui = !gs.large_ui; }
                    else if (sel == KM_ROW_SHARPEN) { if (is_g4) gs.sharpen = (gs.sharpen + 1) % SHARPEN_LEVELS; }
                    else if (sel == KM_ROW_AA) { if (is_g4) gs.aa_off = !gs.aa_off; }
                    else if (sel == KM_ROW_GLOW) { if (is_g4) gs.glow_off = !gs.glow_off; }
                    else if (sel == KM_ROW_SHADOWS) { if (is_g4) gs.hard_shadows = !gs.hard_shadows; }
                    else if (sel == KM_ROW_PHYSICS) { if (is_g4) gs.physics_30 = !gs.physics_30; }
                    else if (sel == KM_ROW_JOLT) { if (is_g4) gs.jolt = !gs.jolt; }
                    else if (sel == KM_ROW_ICON) {
                        if (is_pck && n_icons > 0) icon_idx = (icon_idx + 2) % (n_icons + 1) - 1;
                    }
                    else if (sel == KM_ROW_ENABLED) cfg.enabled = !cfg.enabled;
                    else if (sel == KM_ROW_JOYPAD) cfg.joypad = !cfg.joypad;
                    else if (sel == KM_ROW_PRESET) {
                        for (int i = 0; i < KM_INPUTS; i++)
                            snprintf(cfg.key[i], KM_KEYLEN, "%.*s", KM_KEYLEN - 1,
                                     (have_det && preset == 0) ? detected[i] : km_presets[preset - have_det].keys[i]);
                        cfg.enabled = 1;
                    } else km_step_key(cfg.key[sel - KM_ROW_FIRST_INPUT], 1);
                    break;
                case SDL_CONTROLLER_BUTTON_X:    /* Y: clear this input / automatic icon */
                    if (sel == KM_ROW_ICON) icon_idx = -1;
                    else if (sel >= KM_ROW_FIRST_INPUT)
                        snprintf(cfg.key[sel - KM_ROW_FIRST_INPUT], KM_KEYLEN, "None");
                    break;
                default: break;
            }
        }

        if (sel < scroll) scroll = sel;
        if (sel >= scroll + visible) scroll = sel - visible + 1;

        if (is_pck) {
            snprintf(gs.icon, sizeof gs.icon, "%s", icon_idx >= 0 ? ch->path[icon_idx] : "");
            if (preview_idx != icon_idx) {
                if (preview) SDL_DestroyTexture(preview);
                uint32_t len = 0;
                uint8_t *img = icon_idx >= 0 ? pck_icon_for_path(g->path, ch->path[icon_idx], 1, &len)
                                             : godot_pck_extract_icon(g->path, &len);
                preview = img ? tex_from_png(ren, img, len) : NULL;
                free(img);
                preview_idx = icon_idx;
            }
        }

        SDL_SetRenderDrawColor(ren, 20, 22, 28, 255);
        SDL_RenderClear(ren);

        SDL_SetRenderDrawColor(ren, 14, 15, 20, 255);
        SDL_Rect topbar = { 0, 0, SCREEN_W, HEADER_H };
        SDL_RenderFillRect(ren, &topbar);
        char title[320];
        snprintf(title, sizeof title, "Game settings: %s", g->title);
        draw_text_centered(ren, big, title, SCREEN_W / 2, 8, SCREEN_W - 40, white);
        draw_text_centered(ren, font, info_line, SCREEN_W / 2, HEADER_H + 14, SCREEN_W - 80, dim);

        for (int r = scroll; r < KM_ROWS && r < scroll + visible; r++) {
            int y = list_top + (r - scroll) * row_h;
            if (r == sel) {
                SDL_Rect hl = { 100, y - 2, SCREEN_W - 200, row_h };
                SDL_SetRenderDrawColor(ren, 40, 60, 95, 255);
                SDL_RenderFillRect(ren, &hl);
            }
            const char *label, *value;
            char vbuf[64], acts[56] = "";
            if (r == KM_ROW_PERF) {
                label = "Performance mode";
                value = gs.boost ? "Boost" : "Normal";
                snprintf(acts, sizeof acts, "%s", gs.boost ? "faster; more battery and heat" : "");
            }
            else if (r == KM_ROW_RENDERER) {
                const int vk = gs.renderer == RENDERER_VULKAN;
                label = "Renderer";
                if (gs.renderer == RENDERER_DEFAULT)
                    snprintf(vbuf, sizeof vbuf, "< Default: %s >", renderer_labels[renderer_for_launch(g, RENDERER_DEFAULT, 0)]);
                else
                    snprintf(vbuf, sizeof vbuf, "< %s >", renderer_labels[gs.renderer]);
                value = vbuf;
                snprintf(acts, sizeof acts, "%s", vk && !renderer_available(g, gs.renderer) ? "not available: default is used"
                         : vk ? "often faster; uses more memory" : "");
            }
            else if (r == KM_ROW_BUTTONS) {
                label = "Face buttons";
                value = gs.buttons_positional ? "By position" : "By label";
                snprintf(acts, sizeof acts, "%s", gs.buttons_positional ? "Switch B = game's \"A\" (Xbox layout)" : "Switch A = game's \"A\"");
            }
            else if (r == KM_ROW_SHADERS) {
                label = "Compile shaders";
                value = !is_g4 ? "On first use (Godot 3)" : gs.shaders_upfront ? "All up front" : "On first use";
                snprintf(acts, sizeof acts, "%s", !is_g4 ? "" : gs.shaders_upfront ? "slow first run, no later stalls" : "faster first run");
            }
            else if (r == KM_ROW_SCALE) {
                label = "3D render scale";
                if (!is_g4) value = "100% (Godot 3)";
                else { snprintf(vbuf, sizeof vbuf, "< %d%% >", gs.render_scale); value = vbuf; }
                snprintf(acts, sizeof acts, "%s", !is_g4 ? "" : gs.render_scale < 100 ? "faster, softer 3D; UI stays sharp" : "full resolution");
            }
            else if (r == KM_ROW_INTERFACE) {
                label = "Interface size";
                value = !is_g4 ? "Automatic (Godot 3)" : gs.large_ui ? "Large screen" : "Automatic";
                snprintf(acts, sizeof acts, "%s", !is_g4 ? "" : gs.large_ui ? "smaller text; try if menus don't fit" : "");
            }
            else if (r == KM_ROW_SHARPEN) {
                label = "Sharpening";
                if (!is_g4) value = "Off (Godot 3)";
                else { snprintf(vbuf, sizeof vbuf, "< %s >", sharpen_labels[gs.sharpen]); value = vbuf; }
                snprintf(acts, sizeof acts, "%s", is_g4 && gs.sharpen ? "crisper 3D (FSR 1); small GPU cost" : "");
            }
            else if (r == KM_ROW_AA) {
                label = "Anti-aliasing";
                value = !is_g4 ? "Game default (Godot 3)" : gs.aa_off ? "Off" : "Game default";
                snprintf(acts, sizeof acts, "%s", is_g4 && gs.aa_off ? "jaggier edges, a little faster" : "");
            }
            else if (r == KM_ROW_GLOW) {
                label = "Glow";
                value = !is_g4 ? "Game default (Godot 3)" : gs.glow_off ? "Off" : "Game default";
                snprintf(acts, sizeof acts, "%s", is_g4 && gs.glow_off ? "no bloom; saves GPU time" : "");
            }
            else if (r == KM_ROW_SHADOWS) {
                label = "Soft shadows";
                value = !is_g4 ? "Game default (Godot 3)" : gs.hard_shadows ? "Hard" : "Game default";
                snprintf(acts, sizeof acts, "%s", is_g4 && gs.hard_shadows ? "sharper shadow edges, faster" : "");
            }
            else if (r == KM_ROW_PHYSICS) {
                label = "Physics rate";
                value = !is_g4 ? "Game default (Godot 3)" : gs.physics_30 ? "30 per second" : "Game default";
                snprintf(acts, sizeof acts, "%s", is_g4 && gs.physics_30 ? "less CPU for physics-heavy games" : "");
            }
            else if (r == KM_ROW_JOLT) {
                label = "Physics engine";
                value = !is_g4 ? "Game default (Godot 3)" : gs.jolt ? "Jolt" : "Game default";
                snprintf(acts, sizeof acts, "%s", is_g4 && gs.jolt ? "3D games: try if you get stuck in walls" : "");
            }
            else if (r == KM_ROW_ICON) {
                label = "Icon";
                if (!is_pck) value = "Automatic";
                else if (icon_idx < 0) { snprintf(vbuf, sizeof vbuf, "< Automatic >"); value = vbuf; }
                else {
                    const char *b = strrchr(ch->path[icon_idx], '/');
                    b = b ? b + 1 : ch->path[icon_idx];
                    snprintf(vbuf, sizeof vbuf, "< %.40s  %d/%d >", b, icon_idx + 1, n_icons);
                    value = vbuf;
                }
                snprintf(acts, sizeof acts, "%s", !is_pck ? "" : !preview ? "(no readable image)"
                         : n_icons == 0 ? "no other images found" : "");
            }
            else if (r == KM_ROW_ENABLED) { label = "Keyboard mapping"; value = cfg.enabled ? "On" : "Off"; }
            else if (r == KM_ROW_JOYPAD) { label = "Joypad input too"; value = cfg.joypad ? "Yes" : "No"; }
            else if (r == KM_ROW_PRESET) {
                label = "Preset (A to apply)";
                snprintf(vbuf, sizeof vbuf, "< %s >",
                         (have_det && preset == 0) ? "Detected from game" : km_presets[preset - have_det].name);
                value = vbuf;
            } else {
                int i = r - KM_ROW_FIRST_INPUT;
                label = km_input_labels[i];
                value = cfg.key[i];
                kmd_actions_for_key(info, value, acts, sizeof acts);   /* what the key does in-game */
            }
            SDL_Color vcol = (r >= KM_ROW_FIRST_INPUT && !strcasecmp(value, "None")) ? dim : accent;
            if (r > KM_ROW_BUTTONS && r < KM_ROW_ICON && !is_g4) vcol = dim;   /* Godot 4-only rows */
            if (r == KM_ROW_ICON && !is_pck) vcol = dim;
            if (r >= KM_ROW_FIRST_INPUT && !cfg.enabled) vcol = dim;
            draw_text_left(ren, font, label, 120, y, r == sel ? white : dim);
            draw_text_left(ren, font, acts, 400, y, dim);
            draw_text_right(ren, font, value, SCREEN_W - 120, y, vcol);
            if (r == KM_ROW_ICON && preview) {
                SDL_Rect th = { 300, y, row_h - 4, row_h - 4 };
                SDL_RenderCopy(ren, preview, NULL, &th);
            }
        }
        if (sel == KM_ROW_ICON && preview) {
            /* Larger preview next to the selected row (below it, or above near the bottom). */
            const int ps = 192;
            int ry = list_top + (sel - scroll) * row_h;
            int py = (ry + row_h + 6 + ps + 8 <= list_bottom) ? ry + row_h + 6 : ry - ps - 14;
            SDL_Rect bg = { 400 - 4, py - 4, ps + 8, ps + 8 };
            SDL_SetRenderDrawColor(ren, 70, 90, 130, 255);
            SDL_RenderFillRect(ren, &bg);
            SDL_Rect pr = { 400, py, ps, ps };
            SDL_RenderCopy(ren, preview, NULL, &pr);
        }

        SDL_SetRenderDrawColor(ren, 14, 15, 20, 255);
        SDL_Rect botbar = { 0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H };
        SDL_RenderFillRect(ren, &botbar);
        draw_text_centered(ren, font, "Left/Right: change   L/R: x10   A: next / apply   Y: none   B: save + back   -: cancel",
                           SCREEN_W / 2, SCREEN_H - FOOTER_H + 8, SCREEN_W - 40, dim);

        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }

    const int icon_changed = save && strcmp(gs.icon, gs_orig.icon) != 0;
    if (save && memcmp(&gs, &gs_orig, sizeof gs) != 0)
        settings_save(g, &gs);
    if (save && memcmp(&cfg, &orig, sizeof cfg) != 0) {
        int any = 0;
        for (int i = 0; i < KM_INPUTS; i++)
            if (strcasecmp(cfg.key[i], "None") != 0) any = 1;
        /* Nothing mapped and no file yet: don't create an empty one. */
        if (existed || any)
            keymap_save(g, &cfg);
    }
    free(info);
    if (preview) SDL_DestroyTexture(preview);
    free(ch);
    return icon_changed;
}

#include "itch_browse.h"   /* "Browse itch.io" tab */
#include "parental_lock.h" /* PIN locks: that tab, and the hidden library */
#include "updater.h"       /* engine and picker updates from GitHub */
#include "settings_ui.h"   /* '+' */
#include "delete_game.h"   /* hold A */

/* Header: the title is a pair of tabs, Games and Browse itch.io (ZL / ZR). */
static void draw_tabs(SDL_Renderer *ren, TTF_Font *font, TTF_Font *small, int tab) {
    static const char *names[2] = { "Games", "Browse itch.io" };
    SDL_Color white = { 235, 235, 235, 255 }, dim = { 120, 120, 120, 255 };
    int w[2] = { 0, 0 }, h = 0, gap = 70;
    for (int i = 0; i < 2; i++) TTF_SizeUTF8(font, names[i], &w[i], &h);
    int x = (SCREEN_W - (w[0] + gap + w[1])) / 2;
    draw_text_right(ren, small, "ZL", x - 24, 14, dim);
    for (int i = 0; i < 2; i++) {
        draw_text_left(ren, font, names[i], x, 8, i == tab ? white : dim);
        if (i == tab) {
            SDL_Rect ul = { x, HEADER_H - 6, w[i], 4 };
            SDL_SetRenderDrawColor(ren, 90, 160, 255, 255);
            SDL_RenderFillRect(ren, &ul);
        }
        x += w[i] + gap;
    }
    draw_text_left(ren, small, "ZR", x - gap + 24, 14, dim);
}

/* True while L (left shoulder) is held on any open controller. */
static int picker_l_held(void) {
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (!SDL_IsGameController(i)) continue;
        SDL_GameController *gc = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i));
        if (gc && SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))
            return 1;
    }
    return 0;
}

static void picker_apply_update(void) { upd_apply_self(); }

/* (Re)fills games[] from the SD card, in the chosen order. */
static int load_games(game_entry *games, SDL_Renderer *ren, TTF_Font *big, TTF_Font *font, int old_count) {
    for (int i = 0; i < old_count; i++)
        if (games[i].icon) SDL_DestroyTexture(games[i].icon);
    memset(games, 0, MAX_GAMES * sizeof(game_entry));
    int count = scan_games(games, MAX_GAMES, ren, big, font);
    for (int i = 0; i < count; i++) games[i].scan_index = i;
    games_sort(games, count, -1);
    return count;
}

/* The game whose icon is at this screen position, or -1. */
static int game_at(int x, int y, int scroll, int count) {
    if (y < HEADER_H || y >= SCREEN_H - FOOTER_H) return -1;
    for (int i = 0; i < count; i++) {
        int ix = (i % COLS) * CELL_W + (CELL_W - ICON) / 2;
        int iy = TOP_MARGIN + (i / COLS) * ROW_H - scroll;
        if (x >= ix && x < ix + ICON && y >= iy && y < iy + ICON) return i;
    }
    return -1;
}

/* Top right: what '+' does, and whether there is something new. Drawn on every tab. */
static void draw_plus_hint(SDL_Renderer *ren, TTF_Font *font) {
    char text[64] = "+: Settings";
    SDL_Color col = { 120, 120, 120, 255 };
    SDL_LockMutex(g_upd.lock);
    if (g_upd.downloading >= 0) {
        snprintf(text, sizeof text, "+: Downloading %d%%", g_upd.dl_total > 0 ? (int)(g_upd.dl_now * 100 / g_upd.dl_total) : 0);
        col = (SDL_Color){ 120, 190, 255, 255 };
    }
    SDL_UnlockMutex(g_upd.lock);
    if (text[3] == 'S' && upd_any_update()) {
        snprintf(text, sizeof text, "+: Update(s) available");
        col = (SDL_Color){ 140, 220, 140, 255 };
    }
    draw_text_right(ren, font, text, SCREEN_W - 20, 14, col);
}

/* Fingers on the screen right now, from the console itself, and where the first one is.
   SDL's own finger state can't be relied on for this: a drag could look like a finger that
   stays put. -1 if it can't be read. */
static int touch_now(int *x, int *y) {
    HidTouchScreenState st;
    memset(&st, 0, sizeof st);
    if (hidGetTouchScreenStates(&st, 1) < 1) return -1;
    if (st.count > 0) { *x = (int)st.touches[0].x; *y = (int)st.touches[0].y; }
    return st.count;
}

#define HOLD_MS 2000       /* holding A, or a finger that stays put, this long on a game asks to delete it */
#define HOLD_HINT_MS 600   /* from here on a bar on the game shows it coming */
#define HOLD_SLOP 8        /* a finger that moved more pixels than this isn't holding (any more) */

/* Milliseconds since `at` (a time from hold_start). Never negative: `at` can be 1 ms ahead,
   and an unsigned difference would then be 49 days, i.e. an instant "hold". */
static Uint32 hold_start(void) { return SDL_GetTicks() | 1; }   /* 0 means "not held" */
static Uint32 held_ms(Uint32 at) {
    Sint32 d = (Sint32)(SDL_GetTicks() - at);
    return d > 0 ? (Uint32)d : 0;
}

int game_picker_run(void) {
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) < 0) {
        printf("[picker] SDL init failed: %s\n", SDL_GetError());
        picker_log("SDL init failed: %s", SDL_GetError());
        return 0;
    }
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG | IMG_INIT_WEBP);   /* pck icons may be any of these (or SVG) */
    TTF_Init();

    SDL_Window *win = SDL_CreateWindow("Picker", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       SCREEN_W, SCREEN_H, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
    if (!win) { printf("[picker] window failed: %s\n", SDL_GetError()); picker_log("window failed: %s", SDL_GetError()); return 0; }
    /* No PRESENTVSYNC: on the Switch the GL swap can block on a vblank/fence that
       never returns (the same reason Ren'Py runs with vsync off). SDL_Delay paces us. */
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    if (!ren) { SDL_DestroyWindow(win); printf("[picker] renderer failed: %s\n", SDL_GetError()); picker_log("renderer failed: %s", SDL_GetError()); return 0; }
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
        picker_log("applet (low-memory) mode: showing the warning and exiting");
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
	godot_badge = IMG_LoadTexture(ren, BADGE_GODOT_PATH);


    game_entry *games = (game_entry *)calloc(MAX_GAMES, sizeof(game_entry));
    if (!games) return 0;
    cfg_load();
    net_prepare();
    upd_init(g_self_path);         /* looks for updates in the background */
    int count = load_games(games, ren, title_font, font, 0);

    int chosen = -1, sel = 0, scroll = 0;
    int restart = 0;                    /* leave to start the new version of the picker */
    int open_settings = 0;
    Uint32 a_down = 0, touch_at = 0;    /* when A / the finger went down, 0 = not down */
    int launch_l = 0;                   /* L was held when the launch began */
    int delete_idx = -1;
    char toast[160] = "";
    Uint32 toast_until = 0;
    int running = 1;
    int follow_sel = 0;                 /* snap view to `sel` only right after D-pad nav */
    int touch_down = 0, touch_moved = 0;
    int touch_start_x = 0, touch_start_y = 0, touch_last_y = 0;

    SDL_Color white = { 235, 235, 235, 255 };
    SDL_Color dim   = { 150, 150, 150, 255 };
    int tab = 0;                        /* 0 Games, 1 Browse itch.io */
    int zl_held = 0, zr_held = 0;       /* ZL/ZR are analog trigger axes in SDL */

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            /* ZL / ZR switch tabs (edge-triggered on the trigger axes). */
            if (ev.type == SDL_CONTROLLERAXISMOTION &&
                (ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
                int left = ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT;
                int *held = left ? &zl_held : &zr_held;
                if (ev.caxis.value > 16000 && !*held) {
                    *held = 1;
                    int new_tab = left ? 0 : 1;
                    if (new_tab != tab) {
                        tab = new_tab;
                        a_down = 0;
                        touch_down = 0;
                        if (tab == 0) plock_relock(&g_lock_itch);
                        if (tab == 1) {
                            if (!plock_locked(&g_lock_itch)) itch_enter();   /* locked: no network until the PIN */
                        } else if (games && itch_take_rescan()) {
                            /* A download added a game: rescan the library. */
                            count = load_games(games, ren, title_font, font, count);
                            if (sel >= count) sel = count ? count - 1 : 0;
                            follow_sel = 1;
                        }
                    }
                } else if (ev.caxis.value < 8000) {
                    *held = 0;
                }
                continue;
            }
            /* '+', or a tap on its hint: settings, from every tab. */
            if ((ev.type == SDL_CONTROLLERBUTTONDOWN && ev.cbutton.button == SDL_CONTROLLER_BUTTON_START) ||
                (ev.type == SDL_FINGERDOWN && ev.tfinger.y * SCREEN_H < HEADER_H && ev.tfinger.x * SCREEN_W > SCREEN_W - 300)) {
                if (tab == 0 || g_itch_ui.overlay == 0) open_settings = 1;
                a_down = 0;
                continue;
            }
            if (tab == 1 && plock_locked(&g_lock_itch)) {
                if (ev.type == SDL_QUIT) {
                    chosen = -1;
                    running = 0;
                } else if (ev.type == SDL_CONTROLLERBUTTONDOWN && ev.cbutton.button == SDL_CONTROLLER_BUTTON_B) {
                    if (plock_try_unlock(&g_lock_itch)) itch_enter();        /* physical A */
                }
                continue;
            }
            if (tab == 1) {
                if (ev.type == SDL_CONTROLLERBUTTONDOWN && ev.cbutton.button == SDL_CONTROLLER_BUTTON_BACK &&
                    g_itch_ui.overlay == 0) {                    /* '-': parental lock */
                    plock_menu(&g_lock_itch, ren, title_font, font);
                    continue;
                }
                if (ev.type == SDL_QUIT || itch_handle_event(&ev)) {
                    chosen = -1;
                    running = 0;
                }
                continue;
            }
            /* Quit to hbmenu with the Switch's physical B. Handled before the
               count check so the "no games found" screen isn't a dead-end. NOTE: SDL
               uses positional (Xbox) names on Switch, so physical B is
               SDL_CONTROLLER_BUTTON_A (bottom) and physical A is _BUTTON_B (right). */
            if (ev.type == SDL_QUIT ||
                (ev.type == SDL_CONTROLLERBUTTONDOWN &&
                 ev.cbutton.button == SDL_CONTROLLER_BUTTON_A)) {
                chosen = -1;
                running = 0;
                continue;
            }
            /* Hidden: L3 + '-' (either order) toggles the alternative library
               (see picker_set_library). */
            if (ev.type == SDL_CONTROLLERBUTTONDOWN && games &&
                (ev.cbutton.button == SDL_CONTROLLER_BUTTON_LEFTSTICK || ev.cbutton.button == SDL_CONTROLLER_BUTTON_BACK) &&
                picker_chord_held(ev.cbutton.which, ev.cbutton.button == SDL_CONTROLLER_BUTTON_LEFTSTICK
                                                        ? SDL_CONTROLLER_BUTTON_BACK : SDL_CONTROLLER_BUTTON_LEFTSTICK)) {
                if (g_alt_library) plock_relock(&g_lock_alt);
                else if (!plock_gate(&g_lock_alt, ren, title_font, font)) continue;
                picker_set_library(!g_alt_library);
                count = load_games(games, ren, title_font, font, count);
                a_down = 0;
                sel = 0; scroll = 0; follow_sel = 0;
                continue;
            }
            /* Physical X in the hidden library: its PIN ('-' is taken by the L3 chord). */
            if (g_alt_library && ev.type == SDL_CONTROLLERBUTTONDOWN && ev.cbutton.button == SDL_CONTROLLER_BUTTON_Y) {
                plock_menu(&g_lock_alt, ren, title_font, font);
                continue;
            }
            if (count == 0) continue;   /* no games: only quit is available */
            if (ev.type == SDL_CONTROLLERBUTTONUP && ev.cbutton.button == SDL_CONTROLLER_BUTTON_B) {
                /* Physical A released before HOLD_MS: launch. */
                if (a_down) {
                    if (games[sel].enabled) {
                        chosen = sel;
                        running = 0;
                    } else {
                        snprintf(toast, sizeof toast, games[sel].csharp && engine_enabled(games[sel].engine, games[sel].godot_major)
                                     ? "This C# game needs .NET: press + to install it." : "This game's engine isn't installed: press + to install it.");
                        toast_until = SDL_GetTicks() + 4000;
                    }
                }
                a_down = 0;
            } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                a_down = 0;                     /* any other button: not a hold any more */
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  if (sel > 0)         { sel--;        follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if (sel < count - 1) { sel++;        follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:    if (sel - COLS >= 0) { sel -= COLS;  follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  if (sel + COLS < count) { sel += COLS; follow_sel = 1; } break;
                    case SDL_CONTROLLER_BUTTON_X:   /* Switch physical Y (left) = per-game settings */
                        if (strcmp(games[sel].engine, "godot") == 0 &&
                            settings_screen(ren, title_font, font, &games[sel])) {
                            /* Icon choice changed: rebuild this tile's texture. */
                            uint32_t len = 0;
                            uint8_t *img = godot_pck_icon_with_override(games[sel].path, &len);
                            SDL_Texture *t = img ? tex_from_png(ren, img, len) : NULL;
                            free(img);
                            if (games[sel].icon) SDL_DestroyTexture(games[sel].icon);
                            games[sel].icon = t;
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_B:   /* Switch physical A (right) = confirm/launch */
                        /* Launches when released; held, it asks to delete the game. */
                        a_down = hold_start();
                        launch_l = picker_l_held();
                        break;
                    default: break;
                }
            } else if (ev.type == SDL_FINGERDOWN) {
                /* Just remember where the touch began. Scrolling is driven by polling
                   the live finger position each frame (below); tap-vs-swipe is decided
                   on release. NOTHING is selected on touch-down. */
                touch_down    = 1;
                touch_moved   = 0;
                touch_start_x = (int)(ev.tfinger.x * SCREEN_W);
                touch_start_y = (int)(ev.tfinger.y * SCREEN_H);
                touch_last_y  = touch_start_y;
                touch_at      = hold_start();
            } else if (ev.type == SDL_FINGERMOTION) {
                /* Also between frames (a quick there-and-back): any drag ends the hold. */
                if (SDL_fabsf(ev.tfinger.x * SCREEN_W - touch_start_x) > HOLD_SLOP ||
                    SDL_fabsf(ev.tfinger.y * SCREEN_H - touch_start_y) > HOLD_SLOP) touch_at = 0;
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
                    int i = game_at(touch_start_x, touch_start_y, scroll, count);
                    if (i >= 0 && games[i].enabled) {
                        chosen = i;
                        running = 0;
                        launch_l = picker_l_held();
                    }
                }
                touch_down = 0;
            }
        }

        /* Drag-to-scroll: poll the live finger position every frame while a touch is
           held. This does not depend on SDL_FINGERMOTION events being delivered. */
        if (touch_down) {
            int x = touch_start_x, y = touch_last_y;
            int fingers = touch_now(&x, &y);
            if (fingers != 1) touch_at = 0;        /* lifted, a second finger, or unknown: not a hold */
            if (fingers > 0) {
                scroll -= (y - touch_last_y);      /* the list follows the finger */
                touch_last_y = y;
                int dx = x - touch_start_x, dy = y - touch_start_y;
                if (dx < 0) dx = -dx;
                if (dy < 0) dy = -dy;
                if (dx > 12 || dy > 12) touch_moved = 1;   /* past this, it's a swipe */
                if (dx > HOLD_SLOP || dy > HOLD_SLOP) touch_at = 0;   /* for good: until the next touch */
            }
        }

        /* Held long enough: ask to delete. */
        int hold_idx = -1;
        Uint32 hold_for = 0;
        if (running && tab == 0) {
            if (a_down) { hold_idx = sel; hold_for = held_ms(a_down); }
            else if (touch_down && !touch_moved && touch_at) {
                hold_idx = game_at(touch_start_x, touch_start_y, scroll, count);
                hold_for = held_ms(touch_at);
            }
            if (a_down && held_ms(a_down) >= HOLD_MS) delete_idx = sel;
            else if (touch_down && !touch_moved && touch_at && held_ms(touch_at) >= HOLD_MS) {
                delete_idx = game_at(touch_start_x, touch_start_y, scroll, count);
                touch_at = 0;
            }
            if (delete_idx >= 0 && delete_idx < count) {
                sel = delete_idx;
                if (delete_dialog(ren, title_font, font, games, count, sel, toast, sizeof toast)) {
                    if (games[sel].icon) SDL_DestroyTexture(games[sel].icon);
                    memmove(&games[sel], &games[sel + 1], (size_t)(count - sel - 1) * sizeof *games);
                    memset(&games[--count], 0, sizeof *games);
                    if (sel >= count) sel = count ? count - 1 : 0;
                    if (!toast[0]) snprintf(toast, sizeof toast, "Deleted.");
                    follow_sel = 1;
                }
                if (toast[0]) toast_until = SDL_GetTicks() + 4000;
                a_down = 0;
                touch_down = 0;
                hold_idx = -1;
            }
            delete_idx = -1;
        }

        if (running && open_settings) {
            open_settings = 0;
            touch_down = 0;
            picker_cfg was = g_cfg;
            restart = settings_ui(ren, title_font, font);
            if (memcmp(was.order, g_cfg.order, sizeof was.order)) {
                sel = games_sort(games, count, sel);
                follow_sel = 1;
            }
            if (restart) { chosen = -1; running = 0; }
        }

        /* An engine was installed (in Settings, or since): its games can run now. */
        SDL_LockMutex(g_upd.lock);
        int installed = g_upd.installed_changed;
        g_upd.installed_changed = 0;
        SDL_UnlockMutex(g_upd.lock);
        if (installed) {
            loaders_exist();
            for (int i = 0; i < count; i++)
                games[i].enabled = game_can_run(&games[i]);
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

        if (tab == 1 && plock_locked(&g_lock_itch)) {
            plock_draw_locked(&g_lock_itch, ren, title_font, font);
        } else if (tab == 1) {
            itch_draw(ren, title_font, font);
        } else if (count == 0) {
            draw_text_centered(ren, title_font, g_alt_library ? "No valid games found in sdmc:/renpy_alt/ or sdmc:/godot_alt/" : "No valid games found in sdmc:/renpy/ or sdmc:/godot/",
                               SCREEN_W / 2, SCREEN_H / 2 - 40, SCREEN_W - 80, white);
            draw_text_centered(ren, font, "Put a valid .zip, .apk or .pck there and relaunch, or get one from the itch.io tab (ZR).",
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

                if (i == hold_idx && hold_for > HOLD_HINT_MS) {
                    int w = (int)((int64_t)ICON * (hold_for - HOLD_HINT_MS) / (HOLD_MS - HOLD_HINT_MS));
                    SDL_Rect bar = { ix, iy + ICON - 10, w > ICON ? ICON : w, 10 };
                    SDL_SetRenderDrawColor(ren, 205, 60, 55, 255);
                    SDL_RenderFillRect(ren, &bar);
                }

				if (!games[i].enabled) {
					/* Strip across the bottom of the icon: why the tile is greyed out. */
					SDL_Rect strip = { ix, iy + ICON - 34, ICON, 34 };
					SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
					SDL_SetRenderDrawColor(ren, 0, 0, 0, 190);
					SDL_RenderFillRect(ren, &strip);
					draw_text_centered(ren, font, engine_enabled(games[i].engine, games[i].godot_major) ? "Needs .NET (press +)" : "Engine not installed", ix + ICON / 2, iy + ICON - 30,
									   ICON - 8, (SDL_Color){ 255, 190, 120, 255 });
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

        /* What A does while L is held (settings read once per press and game). */
        const char *l_hint = "A: Launch (OpenGL)   B: Exit";
        static char hint_path[sizeof games[0].path];
        static int hint_setting;
        if (!picker_l_held()) hint_path[0] = 0;
        else if (tab != 1 && sel >= 0 && sel < count && strcmp(games[sel].engine, "godot") == 0) {
            if (strcmp(hint_path, games[sel].path) != 0) {
                game_settings hs;
                settings_load(&games[sel], &hs);
                hint_setting = hs.renderer;
                snprintf(hint_path, sizeof hint_path, "%s", games[sel].path);
            }
            if (renderer_for_launch(&games[sel], hint_setting, 1) == RENDERER_DEKO3D) l_hint = "A: Launch (deko3d)   B: Exit";
        }

        /* Fixed chrome, drawn last so it sits above any scrolled icons: a header
           banner ("Game Engine Loader") and a footer strip (engine version + game count). */
        SDL_SetRenderDrawColor(ren, 14, 15, 20, 255);
        SDL_Rect topbar = { 0, 0, SCREEN_W, HEADER_H };
        SDL_RenderFillRect(ren, &topbar);
        SDL_Rect botbar = { 0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H };
        SDL_RenderFillRect(ren, &botbar);

        draw_tabs(ren, title_font, font, tab);
        draw_plus_hint(ren, font);
        if (toast[0] && SDL_GetTicks() < toast_until) {
            SDL_Rect tr = { 240, SCREEN_H - FOOTER_H - 58, SCREEN_W - 480, 44 };
            SDL_SetRenderDrawColor(ren, 44, 54, 78, 255);
            SDL_RenderFillRect(ren, &tr);
            draw_text_centered(ren, font, toast, SCREEN_W / 2, tr.y + 9, tr.w - 20, white);
        } else {
            toast[0] = 0;
        }

        char verbuf[64], cntbuf[300];
        snprintf(verbuf, sizeof verbuf, "Version %s", LOADER_VERSION);
        if (tab == 1 && plock_locked(&g_lock_itch)) cntbuf[0] = 0;
        else if (tab == 1) itch_tags_label(cntbuf, sizeof cntbuf);
        else snprintf(cntbuf, sizeof cntbuf, "Games found: %d", count);
        int footer_y = SCREEN_H - FOOTER_H + 8;
        draw_text_left(ren, font, verbuf, 20, footer_y, dim);
        draw_text_right(ren, font, cntbuf, SCREEN_W - 20, footer_y, dim);
        if (tab == 1 && plock_locked(&g_lock_itch))
            draw_text_centered(ren, font, "A: Enter PIN   ZL: Games   +: Settings", SCREEN_W / 2, footer_y, SCREEN_W / 2 + 80, dim);
        else if (tab == 1)
            draw_text_centered(ren, font, itch_footer_hint(), SCREEN_W / 2, footer_y, SCREEN_W / 2 + 80, dim);
        else
            draw_text_centered(ren, font,
                               picker_l_held() ? l_hint :
                               g_alt_library ? "A: Launch  Hold A: Delete  Y: Game settings  X: Lock  B: Exit" :
                               "A: Launch  Hold A: Delete  Y: Game settings  ZL/ZR: Tabs  B: Exit",
                               SCREEN_W / 2, footer_y, SCREEN_W / 2 + 80, dim);

        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }

    upd_shutdown();    /* stop downloads/threads, release network services */
    itch_shutdown();
    net_shutdown();

    /* Record the choice as env vars for renpy.loader.find_switch_archive(). */
    int rv = restart ? 2 : 0;
    if (chosen >= 0 && chosen < count) {
        setenv("SWITCH_GAME_ENGINE", games[chosen].engine, 1);
        if (strcmp(games[chosen].engine, "godot") == 0) {
            setenv("GODOT_SWITCH_GAME_PCK", games[chosen].path, 1);
            char major_buf[8];
            snprintf(major_buf, sizeof major_buf, "%d", games[chosen].godot_major);
            setenv("GODOT_SWITCH_ENGINE_MAJOR", major_buf, 1);
            setenv("GODOT_SWITCH_GAME_CSHARP", games[chosen].csharp ? "1" : "0", 1);
            game_settings gs;
            settings_load(&games[chosen], &gs);
            setenv("GODOT_SWITCH_RENDERER", renderer_names[renderer_for_launch(&games[chosen], gs.renderer, launch_l)], 1);
            setenv("GODOT_SWITCH_SHADERS", gs.shaders_upfront ? "upfront" : "lazy", 1);
            /* The 3D render scale travels with the extra arguments (Godot 4 only). */
            /* ...as do the quality overrides (--switch-quality, see godot_switch.cpp). */
            char extra_args[640] = "";
            if (gs.boost)   /* Performance mode: both engines take this. */
                snprintf(extra_args, sizeof extra_args, "--switch-clocks=boost ");
            if (gs.buttons_positional)   /* Both engines; labels is their default. */
                strcat(extra_args, "--switch-buttons=positional ");
            if (games[chosen].godot_major >= 4) {
                if (gs.render_scale < 100)
                    snprintf(extra_args + strlen(extra_args), sizeof extra_args - strlen(extra_args),
                             "--switch-render-scale=%d.%02d ", gs.render_scale / 100, gs.render_scale % 100);
                if (gs.large_ui)
                    strcat(extra_args, "--switch-dpi=96 ");
                if (gs.physics_30)
                    strcat(extra_args, "--switch-physics=30 ");
                if (gs.jolt)
                    strcat(extra_args, JOLT_ARG " ");
                if (gs.sharpen > 0 && gs.sharpen < SHARPEN_LEVELS)
                    snprintf(extra_args + strlen(extra_args), sizeof extra_args - strlen(extra_args),
                             "--switch-sharpen=%s ", sharpen_args[gs.sharpen]);
                if (gs.aa_off || gs.glow_off || gs.hard_shadows) {
                    char q[64] = "";
                    if (gs.aa_off) strcat(q, "msaa:0,ssaa:0,");
                    if (gs.glow_off) strcat(q, "glow:0,");
                    if (gs.hard_shadows) strcat(q, "shadows:0,");
                    q[strlen(q) - 1] = 0;   /* trailing comma */
                    snprintf(extra_args + strlen(extra_args), sizeof extra_args - strlen(extra_args), "--switch-quality=%s ", q);
                }
            }
            snprintf(extra_args + strlen(extra_args), sizeof extra_args - strlen(extra_args), "%s", gs.extra);
#ifdef PICKER_PROFILE_BUILD
            /* TEMP profiling picker (sent over NetLoader only): FPS for every Godot
               game, plus deko3d's per-60-frame GPU timer for Godot 4. */
            snprintf(extra_args + strlen(extra_args), sizeof extra_args - strlen(extra_args), " --print-fps%s",
                     games[chosen].godot_major == 4 ? " --switch-env=DEKO3D_PROFILE=1" : " --switch-log --switch-profile");
#endif
            setenv("GODOT_SWITCH_EXTRA_ARGS", extra_args, 1);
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
    if (godot_badge) SDL_DestroyTexture(godot_badge);
    if (font) TTF_CloseFont(font);
    if (title_font) TTF_CloseFont(title_font);
    TTF_Quit();
    IMG_Quit();
	
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);

    return rv;
}
