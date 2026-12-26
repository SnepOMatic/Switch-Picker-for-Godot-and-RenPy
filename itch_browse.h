/* itch_browse.h -- the picker's "Browse itch.io" tab: search, list, download.

   Included by main.c (like keymap_detect.h) after its drawing, zip and logging
   helpers. Not a web browser: itch.io's HTML is parsed for the few fields we need
   (patterns from the Node-RED prototype).

   Search   Y (tags): https://itch.io/games/<tags, sorted>?page=N&format=json, once
            with tag-godot and once with tag-renpy; results are interleaved and
            badged by engine. Cloudflare challenges 3+ tags from a non-browser.
            B (text): https://itch.io/search?q=...&classification=game&page=N
            &format=json; no engine is known until the download is looked at.
   Game     A on a result loads the game page and lists its uploads
            (<div class="upload"> blocks). Donation/purchase-first pages have none:
            "not supported yet".
   Download A on an upload: GET the game page again (session cookie + csrf_token),
            POST <game>/file/<upload_id>?source=view_game&as_props=1&
            after_download_lightbox=true with csrf_token=..., read "url" from the
            JSON reply, then stream that file to the Godot or Ren'Py folder of the
            active library. Godot .zip / executables are turned into a .pck.

   Networking runs on background threads (one job at a time, plus a thumbnail
   fetcher); the UI only reads results under g_itch.lock. */

#include <curl/curl.h>
#include <ctype.h>
#include <errno.h>

#define ITCH_MAX_RESULTS 240   /* games kept loaded; whole pages are dropped past this */
#define ITCH_PAGE_MAX    144   /* one page: godot + renpy tag pages (36 each, room to spare) */
#define ITCH_MAX_UPLOADS 40
#define ITCH_UA "Mozilla/5.0 (Nintendo Switch; engine-picker) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0 Safari/537.36"

typedef struct {
    char title[160];
    char url[320];
    char thumb_url[400];
    char engine[8];           /* "godot" / "renpy": the search it came from; "" from text search */
    int thumb_state;          /* 0 todo, 1 fetching, 2 bytes ready, 3 failed, 4 texture */
    uint8_t *thumb_data;
    size_t thumb_len;
    SDL_Texture *thumb;
    int page;                 /* results page it came from */
} itch_game;

typedef struct {
    char upload_id[24];
    char filename[200];
    char platform[64];
    char size[32];
    char web_pck[480];        /* browser build: the Godot web export's .pck ("" = normal upload) */
    char web_page[400];       /* ...and its index.html (Referer for the download) */
} itch_upload;

enum { ITCH_JOB_NONE = 0, ITCH_JOB_SEARCH, ITCH_JOB_UPLOADS, ITCH_JOB_DOWNLOAD };

static struct {
    SDL_mutex *lock;
    int inited, net_ours, ssl_ours, curl_ready;
    int insecure_tls;              /* set when the console can't verify itch.io's cert */

    /* search */
    char tags_text[256];           /* as typed */
    char query_text[256];          /* text search, as typed */
    int text_mode;                 /* 1: the list is a text search (B), 0: tags (Y) */
    int page;                      /* last page loaded (1-based) */
    int generation;                /* bumped when the result list is replaced */
    itch_game games[ITCH_MAX_RESULTS];
    int count;
    int no_more;                   /* both searches returned nothing on the last page */
    int first_page;                /* page of games[0] (earlier pages were dropped) */
    int layout_gen;                /* bumped when games[] shift (pages merged/dropped) */
    /* next/previous page from the search job, merged by the UI thread (it owns
       the thumbnail textures, which move with the games) */
    int pend_ready, pend_prepend, pend_n;
    itch_game pend[ITCH_PAGE_MAX];

    /* current job (one at a time) */
    int job, job_running;
    SDL_Thread *job_thread;
    char status[200];              /* "Searching itch.io...", errors */
    int status_error;

    /* game page (uploads) */
    int game_index;
    itch_upload uploads[ITCH_MAX_UPLOADS];
    int upload_count;
    int uploads_ready;
    char uploads_note[200];
    char about[900];               /* start of the page's own text */
    char uploads_page[700];        /* page the uploads came from (game or download page) */
    char uploads_key[120];         /* download page key (phase 2), "" on the game page */

    /* download */
    int dl_upload;                 /* index into uploads */
    volatile int dl_cancel;
    int64_t dl_now, dl_total;
    int dl_done;                   /* 1 ok, -1 failed/cancelled */
    char dl_result[300];
    int dl_rescan;                 /* a game was added: rescan the Games tab */

    /* thumbnails */
    SDL_Thread *thumb_thread;
    volatile int thumb_quit;
    int thumb_hint;                /* first visible tile: fetched first */
} g_itch;

static SDL_mutex *g_itch_log_lock;

static void itch_log(const char *fmt, ...) {
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("[itch] %s\n", line);
    if (g_itch_log_lock) SDL_LockMutex(g_itch_log_lock);
    FILE *f = fopen("sdmc:/switch/game_picker_itch.log", "a");
    if (f) { fprintf(f, "%s\n", line); fclose(f); }
    if (g_itch_log_lock) SDL_UnlockMutex(g_itch_log_lock);
}

/* ---------------------------------------------------------------- strings */

static const char *ci_strstr(const char *h, const char *n) {
    size_t nl = strlen(n);
    for (; *h; h++)
        if (strncasecmp(h, n, nl) == 0) return h;
    return NULL;
}

/* Bounded strstr: first `n` in [h, end). */
static const char *str_in(const char *h, const char *end, const char *n) {
    size_t nl = strlen(n);
    for (; h + nl <= end; h++)
        if (*h == *n && memcmp(h, n, nl) == 0) return h;
    return NULL;
}

/* Copy [s, e) into out, decoding the common HTML entities and dropping tags. */
static void html_text(const char *s, const char *e, char *out, size_t osz) {
    size_t o = 0;
    while (s < e && o + 1 < osz) {
        if (*s == '<') {                         /* strip tags */
            while (s < e && *s != '>') s++;
            if (s < e) s++;
            continue;
        }
        if (*s == '&') {
            const char *semi = memchr(s, ';', (size_t)(e - s) < 10 ? (size_t)(e - s) : 10);
            if (semi) {
                char ent[12];
                size_t n = (size_t)(semi - s - 1);
                memcpy(ent, s + 1, n); ent[n] = 0;
                long cp = -1;
                if (!strcmp(ent, "amp")) cp = '&';
                else if (!strcmp(ent, "lt")) cp = '<';
                else if (!strcmp(ent, "gt")) cp = '>';
                else if (!strcmp(ent, "quot")) cp = '"';
                else if (!strcmp(ent, "apos")) cp = '\'';
                else if (!strcmp(ent, "nbsp")) cp = ' ';
                else if (!strcmp(ent, "lsquo")) cp = 0x2018;
                else if (!strcmp(ent, "rsquo")) cp = 0x2019;
                else if (!strcmp(ent, "ldquo")) cp = 0x201C;
                else if (!strcmp(ent, "rdquo")) cp = 0x201D;
                else if (!strcmp(ent, "ndash")) cp = 0x2013;
                else if (!strcmp(ent, "mdash")) cp = 0x2014;
                else if (!strcmp(ent, "hellip")) cp = 0x2026;
                else if (!strcmp(ent, "bull")) cp = 0x2022;
                else if (!strcmp(ent, "copy")) cp = 0xA9;
                else if (ent[0] == '#') cp = (ent[1] == 'x' || ent[1] == 'X') ? strtol(ent + 2, NULL, 16) : strtol(ent + 1, NULL, 10);
                if (cp > 0) {
                    /* UTF-8 encode */
                    if (cp < 0x80) out[o++] = (char)cp;
                    else if (cp < 0x800 && o + 2 < osz) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000 && o + 3 < osz) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                    else if (o + 4 < osz) { out[o++] = (char)(0xF0 | (cp >> 18)); out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
                    s = semi + 1;
                    continue;
                }
            }
        }
        out[o++] = *s++;
    }
    out[o] = 0;
    /* trim */
    char *a = out;
    while (*a && isspace((unsigned char)*a)) a++;
    if (a != out) memmove(out, a, strlen(a) + 1);
    size_t l = strlen(out);
    while (l && isspace((unsigned char)out[l - 1])) out[--l] = 0;
}

/* The start of a game page's description as plain text: whole paragraphs until there is
   enough for the panel. Falls back to the page's one-line summary. */
static void itch_parse_about(const char *html, char *out, size_t osz) {
    out[0] = 0;
    const char *s = strstr(html, "formatted_description");
    if (s && (s = strchr(s, '>'))) {
        s++;
        int depth = 1, space = 0;
        size_t o = 0;
        while (*s && depth > 0 && o + 8 < osz) {
            if (*s == '<') {
                const char *gt = strchr(s, '>');
                if (!gt) break;
                const int closing = s[1] == '/';
                const char *t = s + 1 + closing;
                size_t tl = 0;
                while (isalnum((unsigned char)t[tl])) tl++;
#define ITCH_TAG(n) (tl == sizeof(n) - 1 && !strncasecmp(t, n, sizeof(n) - 1))
                if (ITCH_TAG("div")) depth += closing ? -1 : 1;
                else if (!closing && (ITCH_TAG("script") || ITCH_TAG("style") || ITCH_TAG("iframe"))) {
                    char end[12];
                    snprintf(end, sizeof end, "</%.*s", (int)tl, t);
                    const char *e = ci_strstr(gt, end);
                    gt = e ? strchr(e, '>') : NULL;
                    if (!gt) break;
                }
                /* Blocks end the line; inline tags (b, a, span) don't even add a space. */
                if (ITCH_TAG("p") || ITCH_TAG("br") || ITCH_TAG("li") || ITCH_TAG("div") || ITCH_TAG("ul") || ITCH_TAG("ol") ||
                    ITCH_TAG("tr") || ITCH_TAG("hr") || (tl == 2 && (t[0] == 'h' || t[0] == 'H') && isdigit((unsigned char)t[1]))) {
                    space = 1;
                    if (closing && o > 260) break;
                }
#undef ITCH_TAG
                s = gt + 1;
                continue;
            }
            if (isspace((unsigned char)*s)) { space = 1; s++; continue; }
            char ch[8];
            size_t cl = 1;
            const unsigned char c = (unsigned char)*s;
            if (c == '&') {
                const char *semi = memchr(s, ';', strnlen(s, 10));
                size_t el = semi ? (size_t)(semi - s) + 1 : 1;
                html_text(s, s + el, ch, sizeof ch);
                if (!ch[0]) { space = 1; s += el; continue; }          /* &nbsp; */
                s += el;
            } else {
                cl = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
                if (strnlen(s, cl) < cl) break;
                memcpy(ch, s, cl);
                ch[cl] = 0;
                s += cl;
            }
            /* The font has no emoji (4-byte characters), nor use for their selectors. */
            if ((unsigned char)ch[0] >= 0xF0 || !strncmp(ch, "\xEF\xB8", 2) || !strcmp(ch, "\xE2\x80\x8D")) continue;
            if (space && o) out[o++] = ' ';
            space = 0;
            cl = strlen(ch);
            memcpy(out + o, ch, cl);
            o += cl;
        }
        out[o] = 0;
    }
    if (strlen(out) < 20) {
        const char *m = strstr(html, "property=\"og:description\"");
        if (!m) m = strstr(html, "name=\"description\"");
        const char *e = m ? strchr(m, '>') : NULL, *v = m ? strstr(m, "content=\"") : NULL;
        if (v && e) {
            v += 9;
            const char *q = strchr(v, '"');
            if (q && (size_t)(q - v) < osz) html_text(v, q, out, osz);
        }
    }
}

/* Value of attr="..." at or after p (before end); returns 1 on success. */
static int attr_after(const char *p, const char *end, const char *attr, char *out, size_t osz) {
    char key[64];
    snprintf(key, sizeof key, "%s=\"", attr);
    const char *k = str_in(p, end, key);
    if (!k) return 0;
    k += strlen(key);
    const char *q = memchr(k, '"', (size_t)(end - k));
    if (!q) return 0;
    html_text(k, q, out, osz);
    return 1;
}

/* Tags as typed -> normalised "tag-x" list (lowercase, [a-z0-9-] only). */
static int itch_parse_tags(const char *text, char tags[][48], int max) {
    int n = 0;
    const char *p = text;
    while (*p && n < max) {
        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ';') p++;
        if (!*p) break;
        char raw[40];
        size_t l = 0;
        while (*p && *p != ' ' && *p != ',' && *p != '\t' && *p != '\n' && *p != '\r' && *p != ';' && l + 1 < sizeof raw) {
            char c = (char)tolower((unsigned char)*p++);
            c = (isalnum((unsigned char)c) || c == '-') ? c : '-';
            if (c == '-' && (l == 0 || raw[l - 1] == '-')) continue;   /* no leading/double '-' */
            raw[l++] = c;
        }
        while (*p && *p != ' ' && *p != ',' && *p != '\t' && *p != '\n' && *p != '\r' && *p != ';') p++;
        while (l && raw[l - 1] == '-') l--;
        raw[l] = 0;
        if (!l) continue;
        if (strncmp(raw, "tag-", 4) == 0) snprintf(tags[n], 48, "%s", raw);
        else snprintf(tags[n], 48, "tag-%s", raw);
        if (strcmp(tags[n], "tag-") == 0) continue;
        n++;
    }
    return n;
}

/* ---------------------------------------------------------------- HTTP */

typedef struct {
    uint8_t *data;
    size_t len, cap, limit;
} itch_buf;

static size_t itch_buf_write(char *ptr, size_t size, size_t nmemb, void *ud) {
    itch_buf *b = (itch_buf *)ud;
    size_t n = size * nmemb;
    if (b->limit && b->len + n > b->limit) return 0;   /* too big: abort */
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 65536;
        while (nc < b->len + n + 1) nc *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, nc);
        if (!nd) return 0;
        b->data = nd;
        b->cap = nc;
    }
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = 0;
    return n;
}

static void itch_buf_free(itch_buf *b) {
    free(b->data);
    memset(b, 0, sizeof *b);
}

static CURL *itch_curl_new(void) {
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_USERAGENT, ITCH_UA);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");      /* gzip/deflate if built in */
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");           /* cookie engine on (session) */
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 256L * 1024L);
    return c;
}

static int itch_tls_error(CURLcode r) {
    return r == CURLE_PEER_FAILED_VERIFICATION || r == CURLE_SSL_CACERT_BADFILE ||
           r == CURLE_SSL_ISSUER_ERROR;
}

/* Perform with the TLS policy: verify first; if the console has no usable CA store
   for this curl build, fall back to an unverified connection (logged once). */
static CURLcode itch_perform(CURL *c) {
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, g_itch.insecure_tls ? 0L : 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, g_itch.insecure_tls ? 0L : 2L);
    CURLcode r = curl_easy_perform(c);
    if (r != CURLE_OK && itch_tls_error(r) && !g_itch.insecure_tls) {
        g_itch.insecure_tls = 1;
        itch_log("TLS: certificate verification failed (%s); continuing WITHOUT verification", curl_easy_strerror(r));
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
        r = curl_easy_perform(c);
    }
    return r;
}

/* Referer (and the matching Origin) for the next itch_request calls; NULL = none.
   The download page's "Download" button POSTs /file/<id> with the download page as
   Referer and no key in the URL: itch.io reads the key from the Referer (HAR). */
static const char *g_itch_referer;

/* GET (or POST when body != NULL) into memory. Returns HTTP status, 0 on failure. */
static long itch_request(CURL *c, const char *url, const char *body, int xhr, itch_buf *out, size_t limit, char *err, size_t errsz) {
    memset(out, 0, sizeof *out);
    out->limit = limit;
    struct curl_slist *hdr = NULL;
    if (xhr) {
        hdr = curl_slist_append(hdr, "X-Requested-With: XMLHttpRequest");
        hdr = curl_slist_append(hdr, "Content-Type: application/x-www-form-urlencoded");
    }
    curl_easy_setopt(c, CURLOPT_REFERER, g_itch_referer);   /* NULL clears it */
    if (g_itch_referer) {
        const char *h = strstr(g_itch_referer, "://");
        if (h) {
            size_t ol = (size_t)(h + 3 - g_itch_referer) + strcspn(h + 3, "/?#");
            char origin[200];
            if (ol < sizeof origin - 9) {
                snprintf(origin, sizeof origin, "Origin: %.*s", (int)ol, g_itch_referer);
                hdr = curl_slist_append(hdr, origin);
            }
        }
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, itch_buf_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 1L);
    if (body) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    } else {
        curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
    }
    CURLcode r = itch_perform(c);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, NULL);
    curl_slist_free_all(hdr);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (r != CURLE_OK) {
        snprintf(err, errsz, "%s", curl_easy_strerror(r));
        itch_log("%s %s -> %s", body ? "POST" : "GET", url, err);
        return 0;
    }
    if (!out->data) itch_buf_write("", 1, 0, out);   /* always NUL-terminated */
    itch_log("%s %s -> %ld (%zu bytes)", body ? "POST" : "GET", url, status, out->len);
    return status;
}

/* ---------------------------------------------------------------- parsing */

/* Search results page: cards split on "game_cell has_cover" (Node-RED prototype). */
static int itch_parse_search(const char *html, const char *engine, itch_game *out, int max) {
    int n = 0;
    const char *marker = "game_cell has_cover";
    const char *p = strstr(html, marker);
    while (p && n < max) {
        const char *next = strstr(p + 1, marker);
        const char *end = next ? next : p + strlen(p);
        itch_game g;
        memset(&g, 0, sizeof g);

        /* title: class="title game_link" ...>TITLE</a> */
        const char *t = str_in(p, end, "class=\"title game_link\"");
        const char *u = str_in(p, end, "href=\"https://");
        if (t && u) {
            const char *gt = memchr(t, '>', (size_t)(end - t));
            const char *close = gt ? str_in(gt, end, "</a>") : NULL;
            if (gt && close) html_text(gt + 1, close, g.title, sizeof g.title);

            /* first link to a *.itch.io/ page */
            const char *h = u;
            while (h && !g.url[0]) {
                const char *s = h + 6;
                const char *q = memchr(s, '"', (size_t)(end - s));
                if (!q) break;
                size_t l = (size_t)(q - s);
                const char *dom = str_in(s, q, ".itch.io/");
                if (dom && l < sizeof g.url && q > dom + 9) {
                    memcpy(g.url, s, l);
                    g.url[l] = 0;
                }
                h = str_in(q, end, "href=\"https://");
            }
            attr_after(p, end, "data-lazy_src", g.thumb_url, sizeof g.thumb_url);
        }
        if (g.title[0] && g.url[0]) {
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (!strcmp(out[i].url, g.url)) { dup = 1; break; }
            if (!dup) {
                snprintf(g.engine, sizeof g.engine, "%s", engine);
                out[n++] = g;
            }
        }
        p = next;
    }
    return n;
}

/* Game page: <div class="upload"> blocks (prototype). */
static int itch_parse_uploads(const char *html, itch_upload *out, int max) {
    int n = 0;
    const char *marker = "<div class=\"upload\">";
    const char *p = strstr(html, marker);
    while (p && n < max) {
        const char *next = strstr(p + 1, marker);
        const char *end = next ? next : p + strlen(p);
        itch_upload up;
        memset(&up, 0, sizeof up);
        if (attr_after(p, end, "data-upload_id", up.upload_id, sizeof up.upload_id)) {
            const char *nm = str_in(p, end, "class=\"name\"");
            if (nm) {
                const char *gt = memchr(nm, '>', (size_t)(end - nm));
                const char *lt = gt ? memchr(gt, '<', (size_t)(end - gt)) : NULL;
                if (gt && lt) html_text(gt + 1, lt, up.filename, sizeof up.filename);
            }
            if (!up.filename[0]) attr_after(p, end, "title", up.filename, sizeof up.filename);
            const char *fs = str_in(p, end, "class=\"file_size\"");
            if (fs) {
                const char *sp = str_in(fs, end, "<span>");
                const char *lt = sp ? memchr(sp + 6, '<', (size_t)(end - sp - 6)) : NULL;
                if (sp && lt) html_text(sp + 6, lt, up.size, sizeof up.size);
            }
            const char *pl = str_in(p, end, "title=\"Download for ");
            if (pl) {
                pl += strlen("title=\"Download for ");
                const char *q = memchr(pl, '"', (size_t)(end - pl));
                if (q) html_text(pl, q, up.platform, sizeof up.platform);
            }
            int dup = 0;
            for (int i = 0; i < n; i++)
                if (!strcmp(out[i].upload_id, up.upload_id)) { dup = 1; break; }
            if (!dup) out[n++] = up;
        }
        p = next;
    }
    return n;
}

/* The game's browser build, if the page embeds one: ".../html/<id>/index.html" on
   itch.zone (or the older hwcdn.net), either as an iframe or HTML-escaped inside
   the "Run game" placeholder's data-iframe. Returns 1 with the URL in out. */
static int itch_find_web_build(const char *html, char *out, size_t osz) {
    out[0] = 0;
    /* undo the escapes the link may sit behind: &quot; &#x2F; &#47; &amp; and JSON \/ */
    size_t hl = strlen(html);
    char *n = (char *)malloc(hl + 1), *o = n;
    if (!n) return 0;
    for (const char *q = html; *q; ) {
        if (q[0] == '\\' && q[1] == '/') { *o++ = '/'; q += 2; }
        else if (!strncmp(q, "&quot;", 6)) { *o++ = '"'; q += 6; }
        else if (!strncasecmp(q, "&#x2f;", 6)) { *o++ = '/'; q += 6; }
        else if (!strncmp(q, "&#47;", 5)) { *o++ = '/'; q += 5; }
        else if (!strncmp(q, "&amp;", 5)) { *o++ = '&'; q += 5; }
        else *o++ = *q++;
    }
    *o = 0;
    static const char *hosts[] = { "itch.zone/html/", "hwcdn.net/html/" };
    int found = 0;
    for (int h = 0; h < 2 && !found; h++) {
        for (const char *m = strstr(n, hosts[h]); m && !found; m = strstr(m + 1, hosts[h])) {
            const char *st = m;                       /* back to the "//" before the host */
            while (st > n && m - st < 120 && !(st[0] == '/' && st[1] == '/')) st--;
            if (!(st[0] == '/' && st[1] == '/')) continue;
            size_t ol = (size_t)snprintf(out, osz, "https:");
            for (const char *q = st; *q && ol + 1 < osz; q++) {
                if (*q == '"' || *q == '\'' || *q == '&' || *q == '?' || *q == '#' ||
                    *q == ' ' || *q == '<' || *q == '>' || *q == '\\') break;
                out[ol++] = *q;
            }
            out[ol] = 0;
            /* keep ".../html/<id>/" and name the page: index.html unless given */
            const char *idp = strstr(out, "/html/");
            const char *slash = idp ? strchr(idp + 6, '/') : NULL;
            if (!slash) { out[0] = 0; continue; }
            size_t l = strlen(out);
            if (!(l > 5 && !strcmp(out + l - 5, ".html"))) {
                size_t cut = (size_t)(slash - out) + 1;
                snprintf(out + cut, osz - cut, "index.html");
            }
            found = 1;
        }
    }
    free(n);
    return found;
}

/* A Godot web export's index.html: the .pck name (from GODOT_CONFIG's
   "executable", else "index") and its size from "fileSizes". 0 if not Godot. */
static int itch_parse_godot_web(const char *html, char *pck, size_t psz, char *size, size_t ssz) {
    if (!strstr(html, "GODOT_CONFIG") && !strstr(html, "new Engine(")) return 0;
    char exe[120] = "index";
    const char *e = strstr(html, "\"executable\"");
    if (e && (e = strchr(e + 12, ':')) != NULL) {
        while (*++e == ' ') ;
        if (*e == '"') {
            size_t l = strcspn(e + 1, "\"");
            if (l && l < sizeof exe) { memcpy(exe, e + 1, l); exe[l] = 0; }
        }
    }
    const char *base = strrchr(exe, '/');
    snprintf(pck, psz, "%s.pck", base ? base + 1 : exe);
    size[0] = 0;
    char key[140];
    snprintf(key, sizeof key, "\"%s\":", pck);
    const char *f = strstr(html, key);
    if (f) {
        double bytes = strtod(f + strlen(key), NULL);
        if (bytes > 0) snprintf(size, ssz, "%.1f MB", bytes / (1024.0 * 1024.0));
    }
    return 1;
}

/* csrf_token: name="csrf_token" ... value="..." in the same tag (either order). */
static int itch_parse_csrf(const char *html, char *out, size_t osz) {
    const char *p = html;
    while ((p = strstr(p, "name=\"csrf_token\"")) != NULL) {
        const char *open = p;
        while (open > html && *open != '<') open--;
        const char *close = strchr(p, '>');
        if (close && attr_after(open, close, "value", out, osz) && out[0]) return 1;
        p++;
    }
    return 0;
}

/* The top-level "url":"https:\/\/..." of a JSON reply (/download_url, /file/<id>).
   The /file/ reply also has a "lightbox" object full of other "url"s (the game
   page among them) and its key order varies, so only depth 1 counts. */
static int itch_parse_json_url(const char *json, char *out, size_t osz) {
    const char *p = NULL;
    int depth = 0;
    for (const char *q = json; *q; q++) {
        if (*q == '"') {
            if (depth == 1 && !strncmp(q, "\"url\"", 5)) {
                const char *r = q + 5;
                while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') r++;
                if (*r == ':') { p = r; break; }
            }
            for (q++; *q && *q != '"'; q++)          /* skip the string */
                if (*q == '\\' && q[1]) q++;
            if (!*q) break;
        } else if (*q == '{' || *q == '[') depth++;
        else if (*q == '}' || *q == ']') depth--;
    }
    if (!p) return 0;
    p = strchr(p, '"');
    if (!p) return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < osz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u' && isxdigit((unsigned char)p[1])) {
                char hex[5] = { p[1], p[2], p[3], p[4], 0 };
                long cp = strtol(hex, NULL, 16);
                out[o++] = cp < 0x80 ? (char)cp : '?';
                p += 5;
                continue;
            }
            out[o++] = *p++;          /* \/ \" \\ */
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = 0;
    return o > 0;
}

/* ---------------------------------------------------------------- Godot .pck */

#define GDPC_MAGIC 0x43504447u

static int copy_range(FILE *in, uint64_t off, uint64_t len, FILE *out) {
    static uint8_t buf[256 * 1024];
    if (fseeko(in, (off_t)off, SEEK_SET) != 0) return 0;
    while (len > 0) {
        size_t chunk = len > sizeof buf ? sizeof buf : (size_t)len;
        if (fread(buf, 1, chunk, in) != chunk) return 0;
        if (fwrite(buf, 1, chunk, out) != chunk) return 0;
        len -= chunk;
    }
    return 1;
}

/* A .pck cut out of an executable may still use offsets from the start of the
   executable (Godot 3 embedded packs; Godot 4 without the relative-file-base flag).
   Rebase them so the .pck stands alone. */
static void pck_rebase(const char *path, uint64_t pck_start, uint64_t pck_size) {
    if (!pck_start) return;
    FILE *f = fopen(path, "r+b");
    if (!f) return;
    uint32_t magic, version, tmp;
    if (!frd_u32(f, &magic) || magic != GDPC_MAGIC || !frd_u32(f, &version)) { fclose(f); return; }
    for (int i = 0; i < 3; i++) frd_u32(f, &tmp);
    if (version == 1) {
        for (int i = 0; i < 16; i++) frd_u32(f, &tmp);
        uint32_t count;
        if (!frd_u32(f, &count) || count > 500000u) { fclose(f); return; }
        long dir = ftell(f);
        /* Decide once: absolute if any offset lies past the pack. */
        int absolute = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t sl; uint64_t ofs, sz;
            if (!frd_u32(f, &sl) || fseek(f, sl, SEEK_CUR) || !frd_u64(f, &ofs) || !frd_u64(f, &sz)) break;
            fseek(f, 16, SEEK_CUR);
            if (ofs >= pck_start && ofs + sz > pck_size) { absolute = 1; break; }
        }
        if (absolute) {
            fseek(f, dir, SEEK_SET);
            for (uint32_t i = 0; i < count; i++) {
                uint32_t sl; uint64_t ofs;
                if (!frd_u32(f, &sl) || fseek(f, sl, SEEK_CUR)) break;
                long at = ftell(f);
                if (!frd_u64(f, &ofs)) break;
                uint64_t nofs = ofs - pck_start;
                fseek(f, at, SEEK_SET);
                uint8_t b[8];
                for (int k = 0; k < 8; k++) b[k] = (uint8_t)(nofs >> (8 * k));
                fwrite(b, 1, 8, f);
                fseek(f, ftell(f), SEEK_SET);   /* switch write -> read */
                fseek(f, 8 + 16, SEEK_CUR);     /* size + md5 */
            }
            itch_log("pck: rebased %u Godot 3 entries by %llu", (unsigned)count, (unsigned long long)pck_start);
        }
    } else if (version >= 2) {
        uint32_t flags; uint64_t file_base;
        long at = ftell(f);
        if (!frd_u32(f, &flags) || !frd_u64(f, &file_base)) { fclose(f); return; }
        if (!(flags & 2u) && file_base >= pck_start && file_base - pck_start < pck_size) {
            uint64_t nb = file_base - pck_start;
            fseek(f, at + 4, SEEK_SET);
            uint8_t b[8];
            for (int k = 0; k < 8; k++) b[k] = (uint8_t)(nb >> (8 * k));
            fwrite(b, 1, 8, f);
            if (version >= 3) {
                fseek(f, ftell(f), SEEK_SET);
                uint64_t dir_off;
                long dat = ftell(f);
                if (frd_u64(f, &dir_off) && dir_off >= pck_start) {
                    uint64_t nd = dir_off - pck_start;
                    fseek(f, dat, SEEK_SET);
                    for (int k = 0; k < 8; k++) b[k] = (uint8_t)(nd >> (8 * k));
                    fwrite(b, 1, 8, f);
                }
            }
            itch_log("pck: rebased Godot 4 file base by %llu", (unsigned long long)pck_start);
        }
    }
    fclose(f);
}

/* Executable with an embedded pack: [exe][pck][u64 pck size][u32 "GDPC"]. */
static int godot_pck_from_exe(const char *exe, const char *out_pck) {
    FILE *f = fopen(exe, "rb");
    if (!f) return 0;
    fseeko(f, 0, SEEK_END);
    uint64_t fsz = (uint64_t)ftello(f);
    int ok = 0;
    if (fsz > 12) {
        fseeko(f, (off_t)(fsz - 12), SEEK_SET);
        uint64_t psz; uint32_t magic;
        if (frd_u64(f, &psz) && frd_u32(f, &magic) && magic == GDPC_MAGIC && psz > 16 && psz <= fsz - 12) {
            uint64_t start = fsz - 12 - psz;
            uint32_t m2 = 0;
            fseeko(f, (off_t)start, SEEK_SET);
            if (frd_u32(f, &m2) && m2 == GDPC_MAGIC) {
                FILE *o = fopen(out_pck, "wb");
                if (o) {
                    ok = copy_range(f, start, psz, o);
                    fclose(o);
                    if (ok) pck_rebase(out_pck, start, psz);
                    else remove(out_pck);
                }
            }
        }
    }
    fclose(f);
    if (ok) itch_log("pck: extracted the pack embedded in %s", exe);
    return ok;
}

/* Stream one zip entry to a file (stored or deflate). */
static int zip_extract_to_file(zipf *z, zentry *e, const char *path) {
    uint8_t lh[30];
    fseek(z->f, e->lho, SEEK_SET);
    if (fread(lh, 1, 30, z->f) != 30 || rd32(lh) != 0x04034b50) return 0;
    long data_off = (long)e->lho + 30 + rd16(lh + 26) + rd16(lh + 28);
    FILE *o = fopen(path, "wb");
    if (!o) return 0;
    int ok = 0;
    if (e->method == 0) {
        ok = copy_range(z->f, (uint64_t)data_off, e->csize, o);
    } else if (e->method == 8) {
        /* Not static: the updater unpacks on its own thread. */
        enum { IN_SZ = 128 * 1024, OUT_SZ = 256 * 1024 };
        uint8_t *in = (uint8_t *)malloc(IN_SZ + OUT_SZ), *outb = in + IN_SZ;
        z_stream s;
        memset(&s, 0, sizeof s);
        if (in && inflateInit2(&s, -MAX_WBITS) == Z_OK) {
            fseek(z->f, data_off, SEEK_SET);
            uint32_t left = e->csize;
            int r = Z_OK;
            while (r != Z_STREAM_END) {
                if (s.avail_in == 0) {
                    size_t chunk = left > IN_SZ ? IN_SZ : left;
                    if (chunk == 0) break;
                    if (fread(in, 1, chunk, z->f) != chunk) break;
                    left -= (uint32_t)chunk;
                    s.next_in = in;
                    s.avail_in = (uInt)chunk;
                }
                s.next_out = outb;
                s.avail_out = OUT_SZ;
                r = inflate(&s, Z_NO_FLUSH);
                if (r != Z_OK && r != Z_STREAM_END) break;
                size_t have = OUT_SZ - s.avail_out;
                if (have && fwrite(outb, 1, have, o) != have) { r = Z_ERRNO; break; }
            }
            ok = (r == Z_STREAM_END);
            inflateEnd(&s);
        }
        free(in);
    }
    if (fclose(o) != 0) ok = 0;
    if (!ok) remove(path);
    return ok;
}

static int name_is_godot_exe(const char *n) {
    const char *b = strrchr(n, '/');
    b = b ? b + 1 : n;
    if (!*b || strstr(n, "__MACOSX")) return 0;
    if (ends_with_ci(b, ".exe") || ends_with_ci(b, ".x86_64") || ends_with_ci(b, ".x86_32") ||
        ends_with_ci(b, ".arm64") || ends_with_ci(b, ".arm32"))
        return 1;
    return strstr(n, ".app/Contents/MacOS/") != NULL;   /* macOS binary */
}

/* Godot download -> <out_pck>. Returns 1 if a pack was written. */
static int godot_make_pck(const char *download, const char *out_pck, char *note, size_t nsz) {
    FILE *mf = fopen(download, "rb");
    uint8_t magic[4] = { 0 };
    if (mf) { if (fread(magic, 1, 4, mf) != 4) memset(magic, 0, 4); fclose(mf); }
    if (!memcmp(magic, "GDPC", 4)) return 0;   /* already a pack: nothing to do */
    if (magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4) {
        zipf z;
        if (!zip_open(&z, download)) { snprintf(note, nsz, "can't read the zip"); return 0; }
        zentry *best = NULL;
        for (int i = 0; i < z.count; i++) {
            zentry *e = &z.entries[i];
            if (ends_with_ci(e->name, ".pck") && !strstr(e->name, "__MACOSX") && (!best || e->usize > best->usize))
                best = e;
        }
        if (best) {
            int ok = zip_extract_to_file(&z, best, out_pck);
            if (ok) itch_log("pck: extracted %s from the zip", best->name);
            else snprintf(note, nsz, "extracting the .pck failed");
            zip_close(&z);
            return ok;
        }
        /* No separate pack: try the executables (largest first) for an embedded one. */
        for (int tries = 0; tries < 4; tries++) {
            zentry *exe = NULL;
            for (int i = 0; i < z.count; i++) {
                zentry *e = &z.entries[i];
                if (e->usize > 0 && name_is_godot_exe(e->name) && (!exe || e->usize > exe->usize)) exe = e;
            }
            if (!exe) break;
            char tmp[700];
            snprintf(tmp, sizeof tmp, "%s.exe.tmp", out_pck);
            int ok = zip_extract_to_file(&z, exe, tmp) && godot_pck_from_exe(tmp, out_pck);
            remove(tmp);
            if (ok) { zip_close(&z); return 1; }
            exe->usize = 0;   /* skip it next round */
        }
        zip_close(&z);
        snprintf(note, nsz, "no Godot .pck found in the zip");
        return 0;
    }
    if (godot_pck_from_exe(download, out_pck)) return 1;
    snprintf(note, nsz, "it isn't a Godot zip, executable or .pck (e.g. .7z/.rar/.tar aren't supported)");
    return 0;
}

/* ---------------------------------------------------------------- network setup */

/* Shared by this tab and the updater (updater.h), which run on their own threads. */
static SDL_mutex *g_net_lock;

/* Before any thread uses the network. */
static void net_prepare(void) {
    if (!g_net_lock) g_net_lock = SDL_CreateMutex();
    if (!g_itch_log_lock) g_itch_log_lock = SDL_CreateMutex();
    remove("sdmc:/switch/game_picker_itch.log");
}

static int net_up_locked(void) {
    if (g_itch.curl_ready) return 1;
    if (s_nxlink_sock < 0) {
        if (!g_itch.net_ours && R_FAILED(socketInitializeDefault())) { itch_log("socketInitializeDefault failed"); return 0; }
        g_itch.net_ours = 1;
    }
    /* curl's libnx TLS backend uses the ssl service (system CA store); harmless for
       other backends. */
    if (!g_itch.ssl_ours && R_SUCCEEDED(sslInitialize(0x3))) g_itch.ssl_ours = 1;
    csrngInitialize();
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) { itch_log("curl_global_init failed"); return 0; }
    curl_version_info_data *vi = curl_version_info(CURLVERSION_NOW);
    itch_log("curl %s, TLS %s", vi ? vi->version : "?", vi && vi->ssl_version ? vi->ssl_version : "none");
    g_itch.curl_ready = 1;
    return 1;
}

static int itch_net_up(void) {
    SDL_LockMutex(g_net_lock);
    int ok = net_up_locked();
    SDL_UnlockMutex(g_net_lock);
    return ok;
}

/* After every thread that uses it has ended. */
static void net_shutdown(void) {
    if (g_itch.curl_ready) { curl_global_cleanup(); csrngExit(); }
    if (g_itch.ssl_ours) sslExit();
    if (g_itch.net_ours) socketExit();
    g_itch.curl_ready = g_itch.ssl_ours = g_itch.net_ours = 0;
}

/* One curl handle for the (sequential) jobs, so they share one cookie session:
   the download page from POST /download_url only works in the session that asked
   for it (a fresh session gets redirected to the game page, then "invalid key"). */
static CURL *g_itch_job_curl;

static CURL *itch_job_curl(void) {
    if (!g_itch_job_curl) g_itch_job_curl = itch_curl_new();
    return g_itch_job_curl;
}

static void itch_set_status(const char *msg, int error) {
    SDL_LockMutex(g_itch.lock);
    snprintf(g_itch.status, sizeof g_itch.status, "%s", msg);
    g_itch.status_error = error;
    SDL_UnlockMutex(g_itch.lock);
}

/* ---------------------------------------------------------------- jobs */

typedef struct { int page; char tags_text[256]; int dir; int text; char query[256]; } itch_search_args;   /* dir: 0 new, 1 next, -1 previous */

/* The "content" string of a ?format=json listing ({"num_items":36,"content":"<div
   class=\"game_cell...","page":1}), decoded into a malloc'd buffer. NULL if absent. */
static char *itch_json_content(const char *json) {
    const char *p = strstr(json, "\"content\"");
    if (!p) return NULL;
    p += 9;
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return NULL;
    p++;
    char *out = (char *)malloc(strlen(p) + 1), *o = out;
    if (!out) return NULL;
    while (*p && *p != '"') {
        if (*p != '\\' || !p[1]) { *o++ = *p++; continue; }
        p++;
        switch (*p) {
            case 'n': *o++ = '\n'; p++; break;
            case 't': *o++ = '\t'; p++; break;
            case 'r': *o++ = '\r'; p++; break;
            case 'b': case 'f': *o++ = ' '; p++; break;
            case 'u': {
                if (!isxdigit((unsigned char)p[1]) || !isxdigit((unsigned char)p[2]) ||
                    !isxdigit((unsigned char)p[3]) || !isxdigit((unsigned char)p[4])) { *o++ = *p++; break; }
                char hex[5] = { p[1], p[2], p[3], p[4], 0 };
                unsigned long cp = strtoul(hex, NULL, 16);
                p += 5;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {   /* surrogate pair */
                    char lo[5] = { p[2], p[3], p[4], p[5], 0 };
                    unsigned long c2 = strtoul(lo, NULL, 16);
                    if (c2 >= 0xDC00 && c2 <= 0xDFFF) { cp = 0x10000 + ((cp - 0xD800) << 10) + (c2 - 0xDC00); p += 6; }
                }
                if (cp < 0x80) *o++ = (char)cp;
                else if (cp < 0x800) { *o++ = (char)(0xC0 | (cp >> 6)); *o++ = (char)(0x80 | (cp & 0x3F)); }
                else if (cp < 0x10000) { *o++ = (char)(0xE0 | (cp >> 12)); *o++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *o++ = (char)(0x80 | (cp & 0x3F)); }
                else { *o++ = (char)(0xF0 | (cp >> 18)); *o++ = (char)(0x80 | ((cp >> 12) & 0x3F)); *o++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *o++ = (char)(0x80 | (cp & 0x3F)); }
                break;
            }
            default: *o++ = *p++; break;     /* \" \\ \/ */
        }
    }
    *o = 0;
    return out;
}

static int itch_job_search(void *arg) {
    itch_search_args a = *(itch_search_args *)arg;
    free(arg);
    if (!itch_net_up()) { itch_set_status("No network (couldn't start sockets).", 1); goto done; }

    char tags[8][48];
    int nt = itch_parse_tags(a.tags_text, tags, 8);
    static const char *engines[2] = { "godot", "renpy" };
    static itch_game found[2][ITCH_PAGE_MAX / 2];   /* text search uses found[0] only */
    static itch_game batch[ITCH_PAGE_MAX];
    int nf[2] = { 0, 0 }, nb = 0;
    char err[160] = "";
    CURL *c = itch_job_curl();
    int nreq = a.text ? 1 : 2;
    for (int e = 0; e < nreq && c; e++) {
        char url[800];
        if (a.text) {
            char *q = curl_easy_escape(c, a.query, 0);
            snprintf(url, sizeof url, "https://itch.io/search?q=%s&classification=game&page=%d&format=json", q ? q : "", a.page);
            curl_free(q);
        } else {
        /* itch.io only answers with the tags in alphabetical order (its own links
           are /games/tag-cats/tag-dogs/tag-renpy; any other order gives no results) */
        char all[9][48];
        int na = 0;
        snprintf(all[na++], 48, "tag-%s", engines[e]);
        for (int i = 0; i < nt && na < 9; i++) {
            int dup = 0;
            for (int k = 0; k < na && !dup; k++) dup = !strcmp(all[k], tags[i]);
            if (!dup) snprintf(all[na++], 48, "%s", tags[i]);
        }
        qsort(all, (size_t)na, sizeof all[0], (int (*)(const void *, const void *))strcmp);
        int o = snprintf(url, sizeof url, "https://itch.io/games");
        for (int i = 0; i < na; i++) o += snprintf(url + o, sizeof url - o, "/%s", all[i]);
        /* format=json: just the result cards, without the rest of the page */
        snprintf(url + o, sizeof url - o, "?page=%d&format=json", a.page);
        }
        itch_buf b;
        long st = itch_request(c, url, NULL, 0, &b, 8u << 20, err, sizeof err);
        if (st == 200 && b.data) {
            const char *d = (const char *)b.data;
            while (*d == ' ' || *d == '\r' || *d == '\n' || *d == '\t') d++;
            char *html = *d == '{' ? itch_json_content(d) : NULL;
            nf[e] = itch_parse_search(html ? html : d, a.text ? "" : engines[e], found[e], ITCH_PAGE_MAX / 2);
            free(html);
        } else if (st == 403 || (st && b.data && strstr((const char *)b.data, "<title>Just a moment"))) {
            /* Cloudflare's browser check (JavaScript) can't be passed from here. 2+ tags
               are still tried every time: a cached result is sometimes served. */
            snprintf(err, sizeof err, !a.text && nt >= 2 ? "This multi-tag search isn't available at this time."
                                                         : "itch.io refused this search (HTTP %ld).", st);
        } else if (st && !err[0]) snprintf(err, sizeof err, "itch.io answered HTTP %ld", st);
        if (st != 200 && b.data && b.len) {          /* keep the refusal page for diagnosis */
            FILE *df = fopen("sdmc:/switch/game_picker_itch_search_err.html", "wb");
            if (df) { fwrite(b.data, 1, b.len, df); fclose(df); }
        }
        itch_log("search %s: %d result(s)", url, nf[e]);
        itch_buf_free(&b);
    }
    /* shared handle: kept (cookies) */

    /* Interleave godot / renpy results. */
    for (int i = 0; i < ITCH_PAGE_MAX / 2; i++)
        for (int e = 0; e < 2; e++)
            if (i < nf[e] && nb < ITCH_PAGE_MAX) {
                found[e][i].page = a.page;
                batch[nb++] = found[e][i];
            }

    SDL_LockMutex(g_itch.lock);
    /* drop duplicates (within the batch, and of games already listed when adding) */
    int keep = 0;
    for (int i = 0; i < nb; i++) {
        int dup = 0;
        for (int k = 0; k < keep && !dup; k++)
            dup = !strcmp(batch[k].url, batch[i].url) && !strcmp(batch[k].engine, batch[i].engine);
        for (int k = 0; a.dir && k < g_itch.count && !dup; k++)
            dup = !strcmp(g_itch.games[k].url, batch[i].url) && !strcmp(g_itch.games[k].engine, batch[i].engine);
        if (!dup) batch[keep++] = batch[i];
    }
    nb = keep;
    if (a.dir == 0) {
        g_itch.text_mode = a.text;
        for (int i = 0; i < g_itch.count; i++) free(g_itch.games[i].thumb_data);
        /* textures are destroyed by the UI thread (itch_ui_reset_textures) */
        g_itch.pend_ready = 0;
        g_itch.count = nb < ITCH_MAX_RESULTS ? nb : ITCH_MAX_RESULTS;
        memcpy(g_itch.games, batch, sizeof(itch_game) * (size_t)g_itch.count);
        g_itch.first_page = g_itch.page = a.page;
        g_itch.no_more = nb == 0;
        g_itch.generation++;
        if (nb == 0) snprintf(g_itch.status, sizeof g_itch.status, "%s", err[0] ? err : a.text ? "No games found." : "No games found for these tags.");
        else g_itch.status[0] = 0;
        g_itch.status_error = nb == 0 && err[0];
    } else if ((nf[0] + nf[1]) == 0) {
        if (a.dir > 0) g_itch.no_more = 1;
        snprintf(g_itch.status, sizeof g_itch.status, "%s", err[0] ? err : a.dir > 0 ? "No more results." : "");
        g_itch.status_error = err[0] != 0;
    } else {
        /* handed to the UI thread (itch_apply_pending); page/first_page move there */
        memcpy(g_itch.pend, batch, sizeof(itch_game) * (size_t)nb);
        g_itch.pend_n = nb;
        g_itch.pend_prepend = a.dir < 0;
        g_itch.pend_ready = 1;
        g_itch.status[0] = 0;
        g_itch.status_error = 0;
    }
    SDL_UnlockMutex(g_itch.lock);
done:
    SDL_LockMutex(g_itch.lock);
    g_itch.job_running = 0;
    SDL_UnlockMutex(g_itch.lock);
    return 0;
}

static int itch_job_uploads(void *arg) {
    (void)arg;
    char url[320];
    SDL_LockMutex(g_itch.lock);
    snprintf(url, sizeof url, "%s", g_itch.games[g_itch.game_index].url);
    SDL_UnlockMutex(g_itch.lock);
    char err[160] = "", note[200] = "";
    itch_upload ups[ITCH_MAX_UPLOADS];
    char page[700] = "", key[120] = "", about[900] = "";
    int n = 0;
    if (!itch_net_up()) snprintf(note, sizeof note, "No network.");
    else {
        CURL *c = itch_job_curl();
        itch_buf b;
        long st = c ? itch_request(c, url, NULL, 0, &b, 8u << 20, err, sizeof err) : 0;
        char web_page[400] = "";
        if (st == 200 && b.data) {
            itch_find_web_build((const char *)b.data, web_page, sizeof web_page);
            itch_parse_about((const char *)b.data, about, sizeof about);
            n = itch_parse_uploads((const char *)b.data, ups, ITCH_MAX_UPLOADS);
            snprintf(page, sizeof page, "%s", url);
            if (n == 0) {
                /* Phase 2 (pay-what-you-want / donation pages): no uploads on the
                   game page. POST <game>/download_url with the page's csrf_token;
                   the reply's "url" is a download page that lists the uploads. */
                char csrf[200] = "";
                itch_parse_csrf((const char *)b.data, csrf, sizeof csrf);
                itch_buf_free(&b);
                char dl_page[700] = "";
                if (csrf[0]) {
                    char *enc = curl_easy_escape(c, csrf, 0);
                    char body[400], purl[400];
                    snprintf(body, sizeof body, "csrf_token=%s", enc ? enc : "");
                    curl_free(enc);
                    snprintf(purl, sizeof purl, "%s/download_url", url);
                    st = itch_request(c, purl, body, 1, &b, 1u << 20, err, sizeof err);
                    if (st == 200 && b.data) itch_parse_json_url((const char *)b.data, dl_page, sizeof dl_page);
                    if (!dl_page[0]) itch_log("download_url reply: %.300s", b.data ? (const char *)b.data : "(none)");
                    itch_buf_free(&b);
                }
                if (dl_page[0]) {
                    st = itch_request(c, dl_page, NULL, 0, &b, 8u << 20, err, sizeof err);
                    if (st == 200 && b.data) {
                        n = itch_parse_uploads((const char *)b.data, ups, ITCH_MAX_UPLOADS);
                        snprintf(page, sizeof page, "%s", dl_page);
                        FILE *dbg = fopen("sdmc:/switch/game_picker_itch_dlpage.html", "wb");   /* diagnosis */
                        if (dbg) { fwrite(b.data, 1, b.len, dbg); fclose(dbg); }
                        const char *k = strstr(dl_page, "/download/");
                        if (k) {
                            k += 10;
                            size_t kl = strcspn(k, "?/#");
                            if (kl < sizeof key) { memcpy(key, k, kl); key[kl] = 0; }
                        }
                    }
                }
                if (n == 0)
                    snprintf(note, sizeof note, dl_page[0] ? "No downloads found on the download page."
                                                           : "This game has no free download (it may need to be bought).");
            }
        } else {
            snprintf(note, sizeof note, "Couldn't load the game page (%s).", err[0] ? err : "HTTP error");
        }
        itch_buf_free(&b);
        /* Browser build ("Run game"): a Godot web export's .pck runs as it is. */
        if (web_page[0] && c && n < ITCH_MAX_UPLOADS) {
            g_itch_referer = url;
            st = itch_request(c, web_page, NULL, 0, &b, 2u << 20, err, sizeof err);
            g_itch_referer = NULL;
            char pck[160], size[32];
            if (st == 200 && b.data && itch_parse_godot_web((const char *)b.data, pck, sizeof pck, size, sizeof size)) {
                itch_upload *w = &ups[n++];
                memset(w, 0, sizeof *w);
                char title[160];
                SDL_LockMutex(g_itch.lock);
                snprintf(title, sizeof title, "%s", g_itch.games[g_itch.game_index].title);
                SDL_UnlockMutex(g_itch.lock);
                snprintf(w->upload_id, sizeof w->upload_id, "web");
                snprintf(w->filename, sizeof w->filename, "%s.pck", title[0] ? title : "game");
                snprintf(w->platform, sizeof w->platform, "Play in browser");
                snprintf(w->size, sizeof w->size, "%s", size);
                snprintf(w->web_page, sizeof w->web_page, "%s", web_page);
                const char *dir_end = strrchr(web_page, '/');
                snprintf(w->web_pck, sizeof w->web_pck, "%.*s/%s", (int)(dir_end - web_page), web_page, pck);
                note[0] = 0;
                itch_log("browser build: %s (%s)", w->web_pck, size[0] ? size : "size ?");
            } else {
                itch_log("browser build %s: not a Godot web export (HTTP %ld)", web_page, st);
            }
            itch_buf_free(&b);
        }
        /* shared handle: kept (cookies) */
    }
    itch_log("uploads for %s: %d (%s)%s", url, n, note[0] ? note : "ok", key[0] ? " via download page" : "");
    SDL_LockMutex(g_itch.lock);
    snprintf(g_itch.uploads_page, sizeof g_itch.uploads_page, "%s", page);
    snprintf(g_itch.uploads_key, sizeof g_itch.uploads_key, "%s", key);
    memcpy(g_itch.uploads, ups, sizeof(itch_upload) * (size_t)n);
    g_itch.upload_count = n;
    snprintf(g_itch.uploads_note, sizeof g_itch.uploads_note, "%s", note);
    snprintf(g_itch.about, sizeof g_itch.about, "%s", about);
    g_itch.uploads_ready = 1;
    g_itch.job_running = 0;
    SDL_UnlockMutex(g_itch.lock);
    return 0;
}

static int itch_progress(void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ud; (void)ultotal; (void)ulnow;
    SDL_LockMutex(g_itch.lock);
    g_itch.dl_now = dlnow;
    g_itch.dl_total = dltotal;
    if (dlnow > 0) g_itch.status[0] = 0;   /* "Requesting..." is over */
    int cancel = g_itch.dl_cancel;
    SDL_UnlockMutex(g_itch.lock);
    return cancel;
}

/* Header callback: the file name from Content-Disposition (filename*= or filename=). */
static size_t itch_header_cb(char *buf, size_t size, size_t nitems, void *ud) {
    size_t n = size * nitems;
    char *out = (char *)ud;   /* char[220] */
    if (n > 20 && strncasecmp(buf, "content-disposition:", 20) == 0) {
        char line[600];
        size_t l = n < sizeof line - 1 ? n : sizeof line - 1;
        memcpy(line, buf, l);
        line[l] = 0;
        const char *v = ci_strstr(line, "filename*=");
        int ext = v != NULL;
        if (!v) v = ci_strstr(line, "filename=");
        if (v) {
            v = strchr(v, '=') + 1;
            if (ext) { const char *q = strstr(v, "''"); if (q) v = q + 2; }   /* UTF-8''name */
            if (*v == '"') v++;
            char raw[220];
            size_t o = 0;
            while (*v && *v != '"' && *v != ';' && *v != '\r' && *v != '\n' && o + 1 < sizeof raw) raw[o++] = *v++;
            raw[o] = 0;
            int dl = 0;
            char *dec = curl_easy_unescape(NULL, raw, 0, &dl);
            snprintf(out, 220, "%s", dec ? dec : raw);
            curl_free(dec);
        }
    }
    return n;
}

/* Base name of a URL path (decoded, no query), "" if it has no extension. */
static void itch_url_filename(const char *url, char *out, size_t osz) {
    out[0] = 0;
    const char *q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    const char *b = url + len;
    while (b > url && b[-1] != '/') b--;
    char raw[300];
    size_t bl = (size_t)(url + len - b);
    if (bl == 0 || bl >= sizeof raw) return;
    memcpy(raw, b, bl);
    raw[bl] = 0;
    int dl = 0;
    char *dec = curl_easy_unescape(NULL, raw, 0, &dl);
    const char *name = dec ? dec : raw;
    const char *dot = strrchr(name, '.');
    if (dot && dot != name && strlen(dot) >= 2 && strlen(dot) <= 8) snprintf(out, osz, "%s", name);
    curl_free(dec);
}

/* Extension from the first bytes: "zip", "pck", "apk" can't be told from zip here. */
static const char *itch_sniff_ext(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return "";
    uint8_t m[4] = { 0 };
    size_t n = fread(m, 1, 4, f);
    fclose(f);
    if (n == 4 && m[0] == 'P' && m[1] == 'K' && m[2] == 3 && m[3] == 4) return ".zip";
    if (n == 4 && !memcmp(m, "GDPC", 4)) return ".pck";
    if (n >= 2 && m[0] == 'M' && m[1] == 'Z') return ".exe";
    if (n == 4 && m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F') return ".x86_64";
    if (n >= 1 && m[0] == '<') return ".html";      /* a web page, not a game */
    return "";
}

/* Which engine a downloaded file is for (text search results have none):
   "renpy", "godot" or "" if it can't be told. */
static const char *itch_detect_engine(const char *path) {
    const char *k = itch_sniff_ext(path);
    if (!strcmp(k, ".pck")) return "godot";
    if (!strcmp(k, ".exe") || !strcmp(k, ".x86_64")) return "godot";   /* exported with the pack inside (checked later) */
    if (strcmp(k, ".zip")) return "";
    zipf z;
    if (!zip_open(&z, path)) return "";
    int renpy = 0, godot = 0, exe = 0;
    for (int i = 0; i < z.count && !renpy; i++) {
        const char *n = z.entries[i].name;
        size_t l = strlen(n);
        if (strstr(n, "renpy/") || !strncmp(n, "assets/x-game/", 14) ||
            (l > 4 && (!strcasecmp(n + l - 4, ".rpa") || !strcasecmp(n + l - 4, ".rpy"))) ||
            (l > 5 && !strcasecmp(n + l - 5, ".rpyc"))) renpy = 1;
        else if ((l > 4 && !strcasecmp(n + l - 4, ".pck")) || (l >= 14 && !strcmp(n + l - 14, "project.binary"))) godot = 1;
        else if ((l > 4 && !strcasecmp(n + l - 4, ".exe")) || (l > 7 && !strcasecmp(n + l - 7, ".x86_64"))) exe = 1;
    }
    zip_close(&z);
    return renpy ? "renpy" : (godot || exe) ? "godot" : "";
}

static void itch_sanitize(char *s) {
    for (; *s; s++)
        if (strchr("/\\:*?\"<>|", *s) || (unsigned char)*s < 32) *s = '_';
}

/* dir + name, not overwriting: "name (2).ext" ... */
static void itch_unique_path(const char *dir, const char *name, char *out, size_t osz) {
    snprintf(out, osz, "%s%s", dir, name);
    struct stat st;
    if (stat(out, &st) != 0) return;
    const char *dot = strrchr(name, '.');
    size_t stem = dot ? (size_t)(dot - name) : strlen(name);
    for (int i = 2; i < 100; i++) {
        snprintf(out, osz, "%s%.*s (%d)%s", dir, (int)stem, name, i, dot ? dot : "");
        if (stat(out, &st) != 0) return;
    }
}

static int itch_job_download(void *arg) {
    (void)arg;
    char game_url[320], title[160], engine[8];
    itch_upload up;
    SDL_LockMutex(g_itch.lock);
    itch_game *g = &g_itch.games[g_itch.game_index];
    snprintf(game_url, sizeof game_url, "%s", g->url);
    snprintf(title, sizeof title, "%s", g->title);
    snprintf(engine, sizeof engine, "%s", g->engine);
    up = g_itch.uploads[g_itch.dl_upload];
    char up_page[700], up_key[120];
    snprintf(up_page, sizeof up_page, "%s", g_itch.uploads_page);
    snprintf(up_key, sizeof up_key, "%s", g_itch.uploads_key);
    g_itch.dl_now = g_itch.dl_total = 0;
    SDL_UnlockMutex(g_itch.lock);

    char result[300] = "", err[160] = "";
    int ok = 0;
    CURL *c = itch_net_up() ? itch_job_curl() : NULL;
    char final_path[700] = "", part[720] = "";
    if (!c) { snprintf(result, sizeof result, "No network."); goto out; }
    char file_url[1200] = "";
    if (up.web_pck[0]) {
        /* browser build: the .pck is a plain file next to its index.html */
        snprintf(file_url, sizeof file_url, "%s", up.web_pck);
        snprintf(engine, sizeof engine, "godot");
        goto have_url;
    }

    /* 1. Game page (with the upload selected): session cookie + csrf_token. */
    char url[700];
    long st = 0;
    if (up_key[0]) {
        /* Phase 2: the download page's key expires about a minute after it is
           issued, so get a fresh one now: game page csrf -> POST /download_url ->
           the new download page (its csrf and key are used below). */
        itch_buf gb;
        char gcsrf[200] = "", page2[700] = "";
        st = itch_request(c, game_url, NULL, 0, &gb, 8u << 20, err, sizeof err);
        if (st == 200 && gb.data) itch_parse_csrf((const char *)gb.data, gcsrf, sizeof gcsrf);
        itch_buf_free(&gb);
        if (gcsrf[0]) {
            char *e2 = curl_easy_escape(c, gcsrf, 0);
            char b2[400], purl[400];
            snprintf(b2, sizeof b2, "csrf_token=%s", e2 ? e2 : "");
            curl_free(e2);
            snprintf(purl, sizeof purl, "%s/download_url", game_url);
            st = itch_request(c, purl, b2, 1, &gb, 1u << 20, err, sizeof err);
            if (st == 200 && gb.data) itch_parse_json_url((const char *)gb.data, page2, sizeof page2);
            itch_buf_free(&gb);
        }
        const char *k = page2[0] ? strstr(page2, "/download/") : NULL;
        if (k) {
            k += 10;
            size_t kl = strcspn(k, "?/#");
            if (kl < sizeof up_key) { memcpy(up_key, k, kl); up_key[kl] = 0; }
            snprintf(up_page, sizeof up_page, "%s", page2);
        }
        snprintf(url, sizeof url, "%s", up_page);
    } else {
        snprintf(url, sizeof url, "%s?upload_id=%s", game_url, up.upload_id);
    }
    itch_buf b;
    st = itch_request(c, url, NULL, 0, &b, 8u << 20, err, sizeof err);
    char csrf[200] = "";
    if (st == 200 && b.data) itch_parse_csrf((const char *)b.data, csrf, sizeof csrf);
    itch_buf_free(&b);
    if (!csrf[0]) { snprintf(result, sizeof result, "Couldn't get a download token (%s).", err[0] ? err : "no csrf_token"); goto out; }

    /* 2. POST for the file URL. */
    char *enc = curl_easy_escape(c, csrf, 0);
    char body[400];
    snprintf(body, sizeof body, "csrf_token=%s", enc ? enc : "");
    curl_free(enc);
    /* As the browser does it (HAR): POST /file/<id> with the page the button is on
       as Referer. On the download page (phase 2) the key is NOT in the URL; itch.io
       takes it from the Referer. Fallback (phase 2 only): the key in the query. */
    char ref_page[700];
    snprintf(ref_page, sizeof ref_page, "%s", url);
    g_itch_referer = ref_page;
    for (int attempt = 0; attempt < (up_key[0] ? 2 : 1) && !file_url[0]; attempt++) {
        if (!up_key[0])
            snprintf(url, sizeof url, "%s/file/%s?source=view_game&as_props=1&after_download_lightbox=true", game_url, up.upload_id);
        else if (attempt == 0)
            snprintf(url, sizeof url, "%s/file/%s?source=game_download&after_download_lightbox=1&as_props=1", game_url, up.upload_id);
        else
            snprintf(url, sizeof url, "%s/file/%s?key=%s&source=game_download&as_props=1", game_url, up.upload_id, up_key);
        st = itch_request(c, url, body, 1, &b, 1u << 20, err, sizeof err);
        if (st == 200 && b.data) itch_parse_json_url((const char *)b.data, file_url, sizeof file_url);
        if (!file_url[0]) itch_log("download reply (attempt %d): %.300s", attempt, b.data ? (const char *)b.data : "(none)");
        else if (up_key[0]) itch_log("download link from the download page (attempt %d)", attempt);
        itch_buf_free(&b);
    }
    g_itch_referer = NULL;
    if (!file_url[0]) { snprintf(result, sizeof result, "itch.io didn't return a download link (%s).", err[0] ? err : "see game_picker_itch.log"); goto out; }

have_url:;
    /* 3. Stream the file into the engine's folder of the active library. */
    const char *dir = !strcmp(engine, "renpy") ? (g_alt_library ? RENPY_GAMES_DIR_ALT : RENPY_GAMES_DIR)
                                               : (g_alt_library ? GODOT_GAMES_DIR_ALT : GODOT_GAMES_DIR);
    mkdir(dir, 0777);
    /* The upload's "name" on the page is a display label, not always a file name:
       download to a temporary file and name it once the server has told us. */
    snprintf(part, sizeof part, "%sitch_%s.part", dir, up.upload_id);
    FILE *f = fopen(part, "wb");
    if (!f) { snprintf(result, sizeof result, "Can't write to %s", dir); goto out; }
    static char fbuf[512 * 1024];
    setvbuf(f, fbuf, _IOFBF, sizeof fbuf);
    char cd_name[220] = "";
    {
        const char *q = strchr(file_url, '?');
        itch_log("download '%s' from %.*s", up.filename, (int)(q ? q - file_url : (int)strlen(file_url)), file_url);
    }
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, itch_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, cd_name);
    curl_easy_setopt(c, CURLOPT_REFERER, up.web_page[0] ? up.web_page : NULL);
    curl_easy_setopt(c, CURLOPT_URL, file_url);
    curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, NULL);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, NULL);   /* default: fwrite */
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);   /* stalled for 60 s: give up */
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, itch_progress);
    CURLcode r = itch_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    int werr = ferror(f);
    fclose(f);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, (curl_write_callback)NULL);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, (void *)NULL);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, (curl_xferinfo_callback)NULL);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 0L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 0L);
    if (r != CURLE_OK || code >= 400 || werr) {
        remove(part);
        if (r == CURLE_ABORTED_BY_CALLBACK) snprintf(result, sizeof result, "Download cancelled.");
        else snprintf(result, sizeof result, "Download failed: %s", r != CURLE_OK ? curl_easy_strerror(r) : werr ? "SD card write error" : "HTTP error");
        itch_log("download failed: %s (HTTP %ld)", curl_easy_strerror(r), code);
        goto out;
    }
    if (!strcmp(itch_sniff_ext(part), ".html")) {
        char *eff = NULL;
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
        itch_log("got a web page instead of the file (from %.200s)", eff ? eff : "?");
        remove(part);
        snprintf(result, sizeof result, "itch.io sent a web page instead of the file; nothing saved.");
        goto out;
    }
    /* Name: Content-Disposition, else the final URL's file name, else the label
       plus an extension from the file's first bytes. */
    {
        char name[240] = "";
        if (up.web_pck[0]) snprintf(name, sizeof name, "%s", up.filename);   /* "<title>.pck", not index.pck */
        else if (cd_name[0]) snprintf(name, sizeof name, "%s", cd_name);
        if (!name[0]) {
            char *eff = NULL;
            curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
            if (eff) itch_url_filename(eff, name, sizeof name);
        }
        if (!name[0]) itch_url_filename(file_url, name, sizeof name);
        if (!name[0]) snprintf(name, sizeof name, "%s%s", up.filename[0] ? up.filename : (title[0] ? title : "download"), itch_sniff_ext(part));
        itch_sanitize(name);
        itch_unique_path(dir, name, final_path, sizeof final_path);
        rename(part, final_path);
        itch_log("saved as %s", final_path);
        if (!engine[0]) {
            /* text search: the file says which engine it's for (saved in the Godot
               folder until then) */
            const char *det = itch_detect_engine(final_path);
            itch_log("engine from the file: %s", det[0] ? det : "unknown");
            if (!strcmp(det, "renpy")) {
                const char *rdir = g_alt_library ? RENPY_GAMES_DIR_ALT : RENPY_GAMES_DIR;
                char moved[700];
                mkdir(rdir, 0777);
                itch_unique_path(rdir, name, moved, sizeof moved);
                if (rename(final_path, moved) == 0) snprintf(final_path, sizeof final_path, "%s", moved);
            }
            if (!det[0]) {
                snprintf(result, sizeof result, "Saved %s, but couldn't tell if it's a Godot or Ren'Py game.", final_path);
                goto out;
            }
            snprintf(engine, sizeof engine, "%s", det);
        }
    }

    /* 4. Godot: make a .pck the picker can run. */
    const char *kind = itch_sniff_ext(final_path);
    if (!strcmp(engine, "godot") && strcmp(kind, ".pck") != 0 && !ends_with_ci(final_path, ".apk")) {
        char pck_name[200], pck_path[720], note[160] = "";
        snprintf(pck_name, sizeof pck_name, "%s.pck", title[0] ? title : "game");
        itch_sanitize(pck_name);
        itch_unique_path(dir, pck_name, pck_path, sizeof pck_path);
        itch_set_status("Extracting the Godot .pck...", 0);
        if (godot_make_pck(final_path, pck_path, note, sizeof note)) {
            remove(final_path);
            snprintf(result, sizeof result, "Saved %s", pck_path);
            ok = 1;
        } else {
            snprintf(result, sizeof result, "Saved %s, but %s.", final_path, note);
        }
    } else if (!strcmp(engine, "renpy") && strcmp(kind, ".zip") != 0) {
        snprintf(result, sizeof result, "Saved %s (the picker runs .zip and .apk Ren'Py games).", final_path);
    } else {
        snprintf(result, sizeof result, "Saved %s", final_path);
        ok = 1;
    }
out:
    /* shared handle: kept (cookies) */
    itch_log("%s", result);
    SDL_LockMutex(g_itch.lock);
    snprintf(g_itch.dl_result, sizeof g_itch.dl_result, "%s", result);
    g_itch.dl_done = ok ? 1 : -1;
    if (final_path[0] && strstr(result, "Saved")) g_itch.dl_rescan = 1;
    g_itch.status[0] = 0;
    g_itch.job_running = 0;
    SDL_UnlockMutex(g_itch.lock);
    return 0;
}

static int itch_start_job(int job, SDL_ThreadFunction fn, void *arg) {
    SDL_LockMutex(g_itch.lock);
    if (g_itch.job_running) { SDL_UnlockMutex(g_itch.lock); free(arg); return 0; }
    g_itch.job = job;
    g_itch.job_running = 1;
    SDL_UnlockMutex(g_itch.lock);
    if (g_itch.job_thread) { SDL_WaitThread(g_itch.job_thread, NULL); g_itch.job_thread = NULL; }
    g_itch.job_thread = SDL_CreateThreadWithStackSize(fn, "itch-job", 512 * 1024, arg);
    if (!g_itch.job_thread) {
        SDL_LockMutex(g_itch.lock);
        g_itch.job_running = 0;
        SDL_UnlockMutex(g_itch.lock);
        free(arg);
        return 0;
    }
    return 1;
}

/* dir: 0 new search (page 1), 1 the page after the last one loaded, -1 the page
   before the first one still loaded. */
static void itch_search_mode(int dir, int text) {
    itch_search_args *a = (itch_search_args *)calloc(1, sizeof *a);
    if (!a) return;
    SDL_LockMutex(g_itch.lock);
    if (g_itch.pend_ready || (dir < 0 && g_itch.first_page <= 1) || (dir > 0 && g_itch.no_more)) {
        SDL_UnlockMutex(g_itch.lock);
        free(a);
        return;
    }
    a->page = dir > 0 ? g_itch.page + 1 : dir < 0 ? g_itch.first_page - 1 : 1;
    a->dir = dir;
    a->text = dir == 0 ? text : g_itch.text_mode;   /* more pages: same kind of search */
    snprintf(a->tags_text, sizeof a->tags_text, "%s", g_itch.tags_text);
    snprintf(a->query, sizeof a->query, "%s", g_itch.query_text);
    snprintf(g_itch.status, sizeof g_itch.status, dir > 0 ? "Loading more results..." : dir < 0 ? "Loading earlier results..." : "Searching itch.io...");
    g_itch.status_error = 0;
    SDL_UnlockMutex(g_itch.lock);
    itch_start_job(ITCH_JOB_SEARCH, itch_job_search, a);
}

/* dir != 0: more of the current list (tags or text); dir == 0: a new tag search. */
static void itch_search(int dir) { itch_search_mode(dir, 0); }

/* ---------------------------------------------------------------- thumbnails */

static int itch_thumb_thread(void *arg) {
    (void)arg;
    CURL *c = NULL;
    while (!g_itch.thumb_quit) {
        int idx = -1, gen = 0, lgen = 0;
        char url[400] = "";
        SDL_LockMutex(g_itch.lock);
        if (g_itch.curl_ready) {
            int start = g_itch.thumb_hint < 0 ? 0 : g_itch.thumb_hint;
            for (int k = 0; k < g_itch.count && idx < 0; k++) {
                int i = (start + k) % g_itch.count;
                if (g_itch.games[i].thumb_state == 0) {
                    if (!g_itch.games[i].thumb_url[0]) { g_itch.games[i].thumb_state = 3; continue; }
                    idx = i;
                }
            }
            if (idx >= 0) {
                g_itch.games[idx].thumb_state = 1;
                snprintf(url, sizeof url, "%s", g_itch.games[idx].thumb_url);
                gen = g_itch.generation;
                lgen = g_itch.layout_gen;
            }
        }
        SDL_UnlockMutex(g_itch.lock);
        if (idx < 0) { SDL_Delay(60); continue; }
        if (!c) c = itch_curl_new();
        itch_buf b;
        char err[160];
        long st = c ? itch_request(c, url, NULL, 0, &b, 4u << 20, err, sizeof err) : 0;
        SDL_LockMutex(g_itch.lock);
        if (gen == g_itch.generation && lgen == g_itch.layout_gen && idx < g_itch.count) {
            if (st == 200 && b.data && b.len) {
                g_itch.games[idx].thumb_data = b.data;
                g_itch.games[idx].thumb_len = b.len;
                g_itch.games[idx].thumb_state = 2;
                b.data = NULL;
            } else {
                g_itch.games[idx].thumb_state = 3;
            }
        }
        SDL_UnlockMutex(g_itch.lock);
        itch_buf_free(&b);
    }
    if (c) curl_easy_cleanup(c);
    return 0;
}

/* ---------------------------------------------------------------- UI */

typedef struct {
    int sel, scroll, follow;
    int overlay;            /* 0 grid, 1 uploads list, 2 downloading/result */
    int up_sel;
    int seen_generation;
    SDL_Texture *tex_of[ITCH_MAX_RESULTS];
} itch_ui;

static itch_ui g_itch_ui;

static void itch_init(void) {
    if (g_itch.inited) return;
    g_itch.lock = SDL_CreateMutex();
    g_itch.inited = 1;
    g_itch.thumb_hint = 0;
    g_itch_ui.seen_generation = -1;
}

/* Called when the Browse tab is shown. First visit: start the default search. */
static void itch_enter(void) {
    itch_init();
    if (!g_itch.thumb_thread) {
        g_itch.thumb_quit = 0;
        g_itch.thumb_thread = SDL_CreateThreadWithStackSize(itch_thumb_thread, "itch-thumbs", 512 * 1024, NULL);
    }
    SDL_LockMutex(g_itch.lock);
    int need = g_itch.count == 0 && !g_itch.job_running && g_itch.page == 0;
    SDL_UnlockMutex(g_itch.lock);
    if (need) itch_search(0);
}

static void itch_shutdown(void) {
    if (!g_itch.inited) return;
    SDL_LockMutex(g_itch.lock);
    g_itch.dl_cancel = 1;
    SDL_UnlockMutex(g_itch.lock);
    g_itch.thumb_quit = 1;
    if (g_itch.thumb_thread) { SDL_WaitThread(g_itch.thumb_thread, NULL); g_itch.thumb_thread = NULL; }
    if (g_itch.job_thread) { SDL_WaitThread(g_itch.job_thread, NULL); g_itch.job_thread = NULL; }
    for (int i = 0; i < ITCH_MAX_RESULTS; i++) {
        if (g_itch_ui.tex_of[i]) { SDL_DestroyTexture(g_itch_ui.tex_of[i]); g_itch_ui.tex_of[i] = NULL; }
        free(g_itch.games[i].thumb_data);
        g_itch.games[i].thumb_data = NULL;
    }
    if (g_itch_job_curl) { curl_easy_cleanup(g_itch_job_curl); g_itch_job_curl = NULL; }
}

/* Tags via the system keyboard. */
static int itch_edit_tags(void) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return 0;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Search tags");
    swkbdConfigSetGuideText(&kbd, "e.g. cat horror (godot / renpy are added)");
    swkbdConfigSetInitialText(&kbd, g_itch.tags_text);
    swkbdConfigSetStringLenMax(&kbd, 200);
    char out[256] = "";
    Result rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return 0;
    SDL_LockMutex(g_itch.lock);
    snprintf(g_itch.tags_text, sizeof g_itch.tags_text, "%s", out);
    SDL_UnlockMutex(g_itch.lock);
    return 1;
}

/* Text search via the system keyboard. */
static int itch_edit_query(void) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return 0;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Search itch.io");
    swkbdConfigSetGuideText(&kbd, "words in the title or description");
    swkbdConfigSetInitialText(&kbd, g_itch.query_text);
    swkbdConfigSetStringLenMax(&kbd, 200);
    char out[256] = "";
    Result rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return 0;
    char *t = out;
    while (*t == ' ') t++;
    if (!*t) return 0;
    SDL_LockMutex(g_itch.lock);
    snprintf(g_itch.query_text, sizeof g_itch.query_text, "%s", t);
    SDL_UnlockMutex(g_itch.lock);
    return 1;
}

/* Returns 1 to quit the picker (+ on the grid). */
static int itch_handle_event(SDL_Event *ev) {
    if (ev->type != SDL_CONTROLLERBUTTONDOWN) return 0;
    int b = ev->cbutton.button;
    SDL_LockMutex(g_itch.lock);
    /* a page waiting to be merged moves games[]: wait for the next frame */
    int count = g_itch.count, busy = g_itch.job_running || g_itch.pend_ready, nup = g_itch.upload_count, ready = g_itch.uploads_ready;
    int dl_done = g_itch.dl_done;
    SDL_UnlockMutex(g_itch.lock);
    itch_ui *u = &g_itch_ui;

    if (u->overlay == 2) {                       /* downloading / result */
        if (b == SDL_CONTROLLER_BUTTON_A || b == SDL_CONTROLLER_BUTTON_B) {   /* B or A */
            if (busy && g_itch.job == ITCH_JOB_DOWNLOAD) {
                if (b == SDL_CONTROLLER_BUTTON_A) {   /* physical B: cancel */
                    SDL_LockMutex(g_itch.lock);
                    g_itch.dl_cancel = 1;
                    SDL_UnlockMutex(g_itch.lock);
                }
            } else if (dl_done) {
                u->overlay = 1;
            }
        }
        return 0;
    }
    if (u->overlay == 1) {                       /* uploads list */
        switch (b) {
            case SDL_CONTROLLER_BUTTON_A: u->overlay = 0; break;     /* physical B: back */
            case SDL_CONTROLLER_BUTTON_DPAD_UP: if (u->up_sel > 0) u->up_sel--; break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN: if (u->up_sel < nup - 1) u->up_sel++; break;
            case SDL_CONTROLLER_BUTTON_B:                              /* physical A: download */
                if (ready && nup > 0 && !busy) {
                    SDL_LockMutex(g_itch.lock);
                    g_itch.dl_upload = u->up_sel;
                    g_itch.dl_cancel = 0;
                    g_itch.dl_done = 0;
                    g_itch.dl_result[0] = 0;
                    snprintf(g_itch.status, sizeof g_itch.status, "Requesting the download...");
                    SDL_UnlockMutex(g_itch.lock);
                    if (itch_start_job(ITCH_JOB_DOWNLOAD, itch_job_download, NULL)) u->overlay = 2;
                }
                break;
            default: break;
        }
        return 0;
    }
    switch (b) {
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  if (u->sel > 0) { u->sel--; u->follow = 1; } break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if (u->sel < count - 1) { u->sel++; u->follow = 1; } break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    if (u->sel - COLS >= 0) { u->sel -= COLS; u->follow = 1; } break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  if (u->sel + COLS < count) { u->sel += COLS; u->follow = 1; } break;
        default: break;
    }
    /* endless list: the next page loads in the last two rows, the earlier one
       (dropped to keep memory bounded) in the first two */
    if (u->overlay == 0 && !busy && count > 0 &&
        (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN || b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT ||
         b == SDL_CONTROLLER_BUTTON_DPAD_UP || b == SDL_CONTROLLER_BUTTON_DPAD_LEFT)) {
        if (u->sel >= count - 2 * COLS) itch_search(1);
        else if (u->sel < 2 * COLS) itch_search(-1);
    }
    switch (b) {
        case SDL_CONTROLLER_BUTTON_X:                                 /* physical Y: tags */
            if (!busy && itch_edit_tags()) itch_search_mode(0, 0);
            break;
        case SDL_CONTROLLER_BUTTON_A:                                 /* physical B: text search */
            if (!busy && itch_edit_query()) itch_search_mode(0, 1);
            break;
        case SDL_CONTROLLER_BUTTON_Y:                                 /* physical X: more */
            if (!busy && count > 0) itch_search(1);
            break;
        case SDL_CONTROLLER_BUTTON_B:                                 /* physical A: open */
            if (!busy && count > 0) {
                SDL_LockMutex(g_itch.lock);
                g_itch.game_index = u->sel;
                g_itch.uploads_ready = 0;
                g_itch.upload_count = 0;
                g_itch.uploads_note[0] = 0;
                g_itch.about[0] = 0;
                SDL_UnlockMutex(g_itch.lock);
                u->up_sel = 0;
                if (itch_start_job(ITCH_JOB_UPLOADS, itch_job_uploads, NULL)) u->overlay = 1;
            }
            break;
        default: break;
    }
    return 0;
}

/* Centered text, word-wrapped to max_w (up to 4 lines). */
static void itch_draw_wrapped(SDL_Renderer *ren, TTF_Font *font, const char *text, int cx, int y, int max_w, SDL_Color col) {
    char line[400] = "";
    const char *p = text;
    int lines = 0;
    while (*p && lines < 4) {
        size_t len = 0, best = 0;
        while (p[len]) {
            size_t next = len;
            while (p[next] && p[next] != ' ') next++;
            char trial[400];
            size_t tl = next < sizeof trial - 1 ? next : sizeof trial - 1;
            memcpy(trial, p, tl);
            trial[tl] = 0;
            int w = 0, h = 0;
            TTF_SizeUTF8(font, trial, &w, &h);
            if (w > max_w && best > 0) break;
            best = next;
            len = p[next] ? next + 1 : next;
            if (w > max_w) break;   /* a single over-long word: crop it */
        }
        if (best == 0) best = strlen(p);
        size_t l = best < sizeof line - 1 ? best : sizeof line - 1;
        memcpy(line, p, l);
        line[l] = 0;
        draw_text_centered(ren, font, line, cx, y + lines * 30, max_w, col);
        lines++;
        p += best;
        while (*p == ' ') p++;
    }
}

/* The game's own text above its downloads: up to ITCH_ABOUT_LINES lines, left aligned.
   Laid out once per text (measuring it every frame would be slow). Returns its height. */
#define ITCH_ABOUT_LINES 6
static int itch_draw_about(SDL_Renderer *ren, TTF_Font *font, const char *text, int x, int y, int max_w, SDL_Color col) {
    static char laid[sizeof g_itch.about], line[ITCH_ABOUT_LINES][260];
    static int lines;
    if (strcmp(laid, text)) {
        snprintf(laid, sizeof laid, "%s", text);
        lines = 0;
        const char *p = text;
        while (*p && lines < ITCH_ABOUT_LINES) {
            size_t best = 0, len = 0;
            for (;;) {                                    /* add words while they fit */
                while (p[len] == ' ') len++;
                size_t next = len + strcspn(p + len, " ");
                char trial[260];
                if (next == len || next >= sizeof trial) break;
                memcpy(trial, p, next);
                trial[next] = 0;
                int w = 0, h = 0;
                TTF_SizeUTF8(font, trial, &w, &h);
                if (w > max_w && best) break;             /* one over-long word: drawn cropped */
                best = len = next;
                if (w > max_w || !p[next]) break;
            }
            if (!best) break;
            memcpy(line[lines], p, best);
            line[lines][best] = 0;
            p += best;
            while (*p == ' ') p++;
            lines++;
        }
        if (*p && lines) {                                /* more on the page */
            char *l = line[lines - 1];
            char *sp = strlen(l) > 40 ? strrchr(l, ' ') : NULL;
            if (sp) *sp = 0;
            strncat(l, "...", sizeof line[0] - strlen(l) - 1);
        }
    }
    for (int i = 0; i < lines; i++) draw_text_left(ren, font, line[i], x, y + i * 28, col);
    return lines ? lines * 28 + 16 : 0;
}

static void itch_draw_tile_image(SDL_Renderer *ren, SDL_Texture *t, SDL_Rect box) {
    int w = 0, h = 0;
    SDL_QueryTexture(t, NULL, NULL, &w, &h);
    if (w <= 0 || h <= 0) return;
    double s = (double)box.w / w < (double)box.h / h ? (double)box.w / w : (double)box.h / h;
    SDL_Rect d = { box.x + (box.w - (int)(w * s)) / 2, box.y + (box.h - (int)(h * s)) / 2, (int)(w * s), (int)(h * s) };
    SDL_RenderCopy(ren, t, NULL, &d);
}

/* Removes games[from .. from+n) with their textures (UI thread, lock held). */
static void itch_ui_drop(itch_ui *u, int from, int n) {
    if (n <= 0) return;
    for (int i = from; i < from + n; i++) {
        if (u->tex_of[i]) { SDL_DestroyTexture(u->tex_of[i]); u->tex_of[i] = NULL; }
        free(g_itch.games[i].thumb_data);
        g_itch.games[i].thumb_data = NULL;
    }
    int tail = g_itch.count - from - n;
    memmove(&g_itch.games[from], &g_itch.games[from + n], sizeof(itch_game) * (size_t)tail);
    memmove(&u->tex_of[from], &u->tex_of[from + n], sizeof(SDL_Texture *) * (size_t)tail);
    for (int i = g_itch.count - n; i < g_itch.count; i++) u->tex_of[i] = NULL;
    g_itch.count -= n;
    if (u->sel >= from + n) u->sel -= n;
    else if (u->sel >= from) u->sel = from;
}

/* Merges the search job's next/previous page (UI thread, lock held). Whole pages
   are dropped from the far end to stay within ITCH_MAX_RESULTS. */
static void itch_apply_pending(itch_ui *u) {
    if (!g_itch.pend_ready) return;
    g_itch.pend_ready = 0;
    int n = g_itch.pend_n;
    if (n > ITCH_MAX_RESULTS) n = ITCH_MAX_RESULTS;
    if (!g_itch.pend_prepend) {
        int drop = 0;
        while (g_itch.count - drop + n > ITCH_MAX_RESULTS && drop < g_itch.count) {
            int pg = g_itch.games[drop].page;
            while (drop < g_itch.count && g_itch.games[drop].page == pg) drop++;
        }
        if (drop) {
            itch_ui_drop(u, 0, drop);
            u->scroll -= (drop / COLS) * ROW_H;
            g_itch.first_page = g_itch.count ? g_itch.games[0].page : g_itch.pend[0].page;
        }
        memcpy(&g_itch.games[g_itch.count], g_itch.pend, sizeof(itch_game) * (size_t)n);
        g_itch.count += n;
        g_itch.page = g_itch.pend[0].page;
        if (!drop && g_itch.count == n) g_itch.first_page = g_itch.page;
    } else {
        int keep = g_itch.count;
        while (keep + n > ITCH_MAX_RESULTS && keep > 0) {
            int pg = g_itch.games[keep - 1].page;
            while (keep > 0 && g_itch.games[keep - 1].page == pg) keep--;
        }
        if (keep < g_itch.count) {
            int sel = u->sel;
            itch_ui_drop(u, keep, g_itch.count - keep);
            u->sel = sel < keep ? sel : (keep ? keep - 1 : 0);
            g_itch.page = keep ? g_itch.games[keep - 1].page : g_itch.pend[0].page;
            g_itch.no_more = 0;
        }
        memmove(&g_itch.games[n], &g_itch.games[0], sizeof(itch_game) * (size_t)g_itch.count);
        memmove(&u->tex_of[n], &u->tex_of[0], sizeof(SDL_Texture *) * (size_t)g_itch.count);
        for (int i = 0; i < n; i++) u->tex_of[i] = NULL;
        memcpy(&g_itch.games[0], g_itch.pend, sizeof(itch_game) * (size_t)n);
        g_itch.count += n;
        u->sel += n;
        u->scroll += ((n + COLS - 1) / COLS) * ROW_H;
        g_itch.first_page = g_itch.pend[0].page;
    }
    /* a thumbnail in flight belongs to a slot that may have moved: fetch it again */
    for (int i = 0; i < g_itch.count; i++)
        if (g_itch.games[i].thumb_state == 1) g_itch.games[i].thumb_state = 0;
    g_itch.layout_gen++;
    u->follow = 1;
    itch_log("pages %d..%d loaded, %d games", g_itch.first_page, g_itch.page, g_itch.count);
}

/* Draws the Browse tab's content area (header/footer are drawn by the caller). */
static void itch_draw(SDL_Renderer *ren, TTF_Font *title_font, TTF_Font *font) {
    itch_ui *u = &g_itch_ui;
    SDL_Color white = { 235, 235, 235, 255 }, dim = { 150, 150, 150, 255 }, red = { 255, 140, 120, 255 };

    SDL_LockMutex(g_itch.lock);
    if (g_itch.generation != u->seen_generation) {   /* new result list: drop old textures */
        for (int i = 0; i < ITCH_MAX_RESULTS; i++)
            if (u->tex_of[i]) { SDL_DestroyTexture(u->tex_of[i]); u->tex_of[i] = NULL; }
        u->seen_generation = g_itch.generation;
        u->sel = 0; u->scroll = 0;
    }
    itch_apply_pending(u);
    int count = g_itch.count;
    /* Thumbnails fetched since the last frame -> textures (main thread only). */
    for (int i = 0; i < count; i++) {
        itch_game *g = &g_itch.games[i];
        if (g->thumb_state == 2) {
            u->tex_of[i] = tex_from_png(ren, g->thumb_data, (uint32_t)g->thumb_len);
            free(g->thumb_data);
            g->thumb_data = NULL;
            g->thumb_state = u->tex_of[i] ? 4 : 3;
        }
    }
    if (u->sel >= count) u->sel = count ? count - 1 : 0;

    /* scroll to the selection */
    if (u->follow) {
        int row = u->sel / COLS;
        int rowtop = TOP_MARGIN + row * ROW_H - u->scroll;
        if (rowtop < TOP_MARGIN) u->scroll -= TOP_MARGIN - rowtop;
        if (rowtop + ROW_H > SCREEN_H - FOOTER_H) u->scroll += rowtop + ROW_H - (SCREEN_H - FOOTER_H);
        u->follow = 0;
    }
    int rows = (count + COLS - 1) / COLS;
    int max_scroll = TOP_MARGIN + rows * ROW_H - (SCREEN_H - FOOTER_H);
    if (max_scroll < 0) max_scroll = 0;
    if (u->scroll > max_scroll) u->scroll = max_scroll;
    if (u->scroll < 0) u->scroll = 0;
    g_itch.thumb_hint = (u->scroll / ROW_H) * COLS;

    for (int i = 0; i < count; i++) {
        itch_game *g = &g_itch.games[i];
        int col = i % COLS, row = i / COLS;
        int ix = col * CELL_W + (CELL_W - ICON) / 2;
        int iy = TOP_MARGIN + row * ROW_H - u->scroll;
        if (iy + ROW_H < 0 || iy > SCREEN_H) continue;
        if (i == u->sel && u->overlay == 0) {
            SDL_Rect hl = { ix - 8, iy - 8, ICON + 16, ICON + 16 };
            SDL_SetRenderDrawColor(ren, 90, 160, 255, 255);
            SDL_RenderFillRect(ren, &hl);
        }
        SDL_Rect box = { ix, iy, ICON, ICON };
        SDL_SetRenderDrawColor(ren, 34, 37, 46, 255);
        SDL_RenderFillRect(ren, &box);
        if (u->tex_of[i]) itch_draw_tile_image(ren, u->tex_of[i], box);
        else draw_text_centered(ren, title_font, g->thumb_state == 3 ? "?" : "...", ix + ICON / 2, iy + ICON / 2 - 20, ICON, dim);
        SDL_Rect badge_dst = { ix, iy, BADGE, BADGE };
        if (g->engine[0])
            SDL_RenderCopy(ren, !strcmp(g->engine, "renpy") ? renpy_badge : (godot_badge ? godot_badge : godot4_badge), NULL, &badge_dst);
        draw_text_centered(ren, font, g->title, ix + ICON / 2, iy + ICON + 6, CELL_W - 8, i == u->sel ? white : dim);
    }

    char status[200];
    snprintf(status, sizeof status, "%s", g_itch.status);
    int status_error = g_itch.status_error, busy = g_itch.job_running;
    SDL_UnlockMutex(g_itch.lock);

    if (count == 0 && status[0])
        draw_text_centered(ren, title_font, status, SCREEN_W / 2, SCREEN_H / 2 - 20, SCREEN_W - 80, status_error ? red : white);
    else if (status[0] && u->overlay == 0) {
        SDL_Rect bar = { 0, SCREEN_H - FOOTER_H - 34, SCREEN_W, 34 };
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 200);
        SDL_RenderFillRect(ren, &bar);
        draw_text_centered(ren, font, status, SCREEN_W / 2, SCREEN_H - FOOTER_H - 30, SCREEN_W - 40, status_error ? red : white);
    }

    if (u->overlay) {
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 170);
        SDL_Rect full = { 0, HEADER_H, SCREEN_W, SCREEN_H - HEADER_H - FOOTER_H };
        SDL_RenderFillRect(ren, &full);
        SDL_Rect panel = { 140, HEADER_H + 30, SCREEN_W - 280, SCREEN_H - HEADER_H - FOOTER_H - 60 };
        SDL_SetRenderDrawColor(ren, 26, 29, 37, 255);
        SDL_RenderFillRect(ren, &panel);

        SDL_LockMutex(g_itch.lock);
        itch_game *g = &g_itch.games[g_itch.game_index];
        draw_text_centered(ren, title_font, g->title, SCREEN_W / 2, panel.y + 14, panel.w - 40, white);
        int y = panel.y + 70;
        if (u->overlay == 1) {
            if (!g_itch.uploads_ready)
                draw_text_centered(ren, font, "Loading downloads...", SCREEN_W / 2, y + 40, panel.w - 40, dim);
            else y += itch_draw_about(ren, font, g_itch.about, panel.x + 34, y - 6, panel.w - 68, white);
            if (g_itch.uploads_ready && g_itch.upload_count == 0)
                itch_draw_wrapped(ren, font, g_itch.uploads_note, SCREEN_W / 2, y + 40, panel.w - 60, red);
            else if (g_itch.uploads_ready) {
                int visible = (panel.y + panel.h - 50 - y) / 44;
                int first = u->up_sel >= visible ? u->up_sel - visible + 1 : 0;
                for (int i = first; i < g_itch.upload_count && i < first + visible; i++) {
                    itch_upload *up = &g_itch.uploads[i];
                    SDL_Rect row = { panel.x + 20, y - 4, panel.w - 40, 40 };
                    if (i == u->up_sel) {
                        SDL_SetRenderDrawColor(ren, 40, 60, 95, 255);
                        SDL_RenderFillRect(ren, &row);
                    }
                    draw_text_left(ren, font, up->filename, panel.x + 34, y + 4, i == u->up_sel ? white : dim);
                    char meta[120];
                    snprintf(meta, sizeof meta, "%s%s%s", up->platform, up->platform[0] && up->size[0] ? "  ·  " : "", up->size);
                    draw_text_right(ren, font, meta, panel.x + panel.w - 34, y + 4, dim);
                    y += 44;
                }
            }
            draw_text_centered(ren, font, "A: Download   B: Back", SCREEN_W / 2, panel.y + panel.h - 40, panel.w - 40, dim);
        } else {
            itch_upload *up = &g_itch.uploads[g_itch.dl_upload];
            draw_text_centered(ren, font, up->filename, SCREEN_W / 2, y, panel.w - 40, dim);
            if (g_itch.job_running) {
                char line[160];
                if (g_itch.dl_total > 0)
                    snprintf(line, sizeof line, "%.1f / %.1f MB", g_itch.dl_now / 1048576.0, g_itch.dl_total / 1048576.0);
                else if (g_itch.dl_now > 0)
                    snprintf(line, sizeof line, "%.1f MB", g_itch.dl_now / 1048576.0);
                else
                    snprintf(line, sizeof line, "%s", g_itch.status[0] ? g_itch.status : "Starting...");
                SDL_Rect track = { panel.x + 60, y + 70, panel.w - 120, 24 };
                SDL_SetRenderDrawColor(ren, 50, 54, 66, 255);
                SDL_RenderFillRect(ren, &track);
                if (g_itch.dl_total > 0) {
                    SDL_Rect fill = track;
                    fill.w = (int)((double)track.w * g_itch.dl_now / g_itch.dl_total);
                    SDL_SetRenderDrawColor(ren, 90, 160, 255, 255);
                    SDL_RenderFillRect(ren, &fill);
                }
                draw_text_centered(ren, font, line, SCREEN_W / 2, y + 110, panel.w - 40, white);
                if (g_itch.status[0] && g_itch.dl_now > 0)
                    draw_text_centered(ren, font, g_itch.status, SCREEN_W / 2, y + 145, panel.w - 40, dim);
                draw_text_centered(ren, font, "B: Cancel", SCREEN_W / 2, panel.y + panel.h - 40, panel.w - 40, dim);
            } else {
                itch_draw_wrapped(ren, font, g_itch.dl_result, SCREEN_W / 2, y + 90, panel.w - 60, g_itch.dl_done > 0 ? white : red);
                draw_text_centered(ren, font, "A/B: Back", SCREEN_W / 2, panel.y + panel.h - 40, panel.w - 40, dim);
            }
        }
        SDL_UnlockMutex(g_itch.lock);
    }
    (void)busy;
}

/* Footer hint for the Browse tab. */
static const char *itch_footer_hint(void) {
    if (g_itch_ui.overlay) return "";
    return "A: Downloads  Y: Tags  B: Search  X: More  -: Lock  ZL: Games  +: Settings";
}

/* Footer right-hand text: the active tags. */
static void itch_tags_label(char *out, size_t osz) {
    char tags[8][48];
    SDL_LockMutex(g_itch.lock);
    int n = itch_parse_tags(g_itch.tags_text, tags, 8);
    if (g_itch.text_mode) {
        snprintf(out, osz, "Search: %s", g_itch.query_text);
        SDL_UnlockMutex(g_itch.lock);
        return;
    }
    SDL_UnlockMutex(g_itch.lock);
    if (n == 0) { snprintf(out, osz, "Tags: (any)"); return; }
    int o = snprintf(out, osz, "Tags:");
    for (int i = 0; i < n && o < (int)osz; i++) o += snprintf(out + o, osz - o, " %s", tags[i] + 4);
}

/* True once after a download added a game (the Games tab should rescan). */
static int itch_take_rescan(void) {
    if (!g_itch.inited) return 0;
    SDL_LockMutex(g_itch.lock);
    int r = g_itch.dl_rescan;
    g_itch.dl_rescan = 0;
    SDL_UnlockMutex(g_itch.lock);
    return r;
}
