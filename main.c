#include <3ds.h>
#include <citro2d.h>
#include <curl/curl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "data.h"

#define MAXC 720
#define SHOWN 90
#define REFRESH_MS 60000

typedef struct { const char *name; int interval, keep; } Range;
static const Range ranges[4] = {
    {"1D", 15, 96}, {"1W", 60, 168}, {"1M", 240, 180}, {"1Y", 1440, 365}
};

static Candle raw[MAXC], view[SHOWN];
static int nraw, nview, range = 0, candles = 1;
static char status[128] = "Loading...";
static u32 *socbuf;

typedef struct { char *p; size_t n; } Buf;
static size_t on_data(void *d, size_t s, size_t m, void *u) {
    Buf *b = u; size_t len = s * m;
    if (b->n + len > 512 * 1024) return 0;
    char *p = realloc(b->p, b->n + len + 1);
    if (!p) return 0;
    b->p = p; memcpy(p + b->n, d, len); b->n += len; p[b->n] = 0;
    return len;
}

static void fetch(void) {
    char url[128];
    snprintf(url, sizeof url, "https://api.kraken.com/0/public/OHLC?pair=XBTUSD&interval=%d",
             ranges[range].interval);
    Buf b = {0};
    CURL *c = curl_easy_init();
    if (!c) { snprintf(status, sizeof status, "Network setup failed"); return; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "3ds-btc-ticker/1.0");
    curl_easy_setopt(c, CURLOPT_CAINFO, "romfs:/cacert.pem");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        snprintf(status, sizeof status, "%s", curl_easy_strerror(rc));
    } else {
        static Candle tmp[MAXC];
        int n = parse_ohlc(b.p ? b.p : "", tmp, ranges[range].keep, status, sizeof status);
        if (n > 0) {
            memcpy(raw, tmp, n * sizeof *tmp);
            nraw = n;
            nview = bucket(raw, nraw, view, SHOWN);
            time_t t = time(NULL);
            strftime(status, sizeof status, "Updated %H:%M:%S", localtime(&t));
        }
    }
    free(b.p);
}

static C2D_TextBuf tbuf;
static void text(float x, float y, float size, u32 color, const char *s) {
    C2D_Text t;
    C2D_TextParse(&t, tbuf, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, size, size, color);
}

static void draw_top(void) {
    u32 white = C2D_Color32(235, 235, 235, 255), grey = C2D_Color32(120, 125, 140, 255);
    u32 green = C2D_Color32(40, 200, 120, 255), red = C2D_Color32(235, 70, 80, 255);
    u32 orange = C2D_Color32(247, 147, 26, 255);
    char s[64];
    text(8, 4, 0.55f, orange, "BTC / USD");
    if (!nview) { text(8, 110, 0.55f, white, status); return; }

    double first = raw[0].o, last = raw[nraw - 1].c;
    double pct = first ? (last - first) / first * 100.0 : 0;
    snprintf(s, sizeof s, "$%.0f", last);
    text(8, 22, 0.9f, white, s);
    snprintf(s, sizeof s, "%+.2f%%  %s", pct, ranges[range].name);
    text(250, 28, 0.6f, pct >= 0 ? green : red, s);

    double lo = view[0].l, hi = view[0].h;
    for (int i = 1; i < nview; i++) {
        if (view[i].l < lo) lo = view[i].l;
        if (view[i].h > hi) hi = view[i].h;
    }
    if (hi <= lo) hi = lo + 1;
    const float x0 = 6, w = 330, y0 = 58, h = 172;
    #define Y(v) (y0 + h - (float)(((v) - lo) / (hi - lo)) * h)
    for (int g = 0; g <= 4; g++) {
        double v = lo + (hi - lo) * g / 4;
        C2D_DrawRectSolid(x0, Y(v), 0, w, 1, C2D_Color32(45, 50, 65, 255));
        snprintf(s, sizeof s, "%.0f", v);
        text(x0 + w + 4, Y(v) - 6, 0.4f, grey, s);
    }
    float step = w / nview;
    for (int i = 0; i < nview; i++) {
        float x = x0 + i * step + step / 2;
        if (candles) {
            u32 col = view[i].c >= view[i].o ? green : red;
            float top = Y(view[i].o > view[i].c ? view[i].o : view[i].c);
            float bot = Y(view[i].o > view[i].c ? view[i].c : view[i].o);
            float bw = step > 2 ? step - 1 : 1;
            C2D_DrawRectSolid(x - 0.5f, Y(view[i].h), 0, 1, Y(view[i].l) - Y(view[i].h) + 1, col);
            C2D_DrawRectSolid(x - bw / 2, top, 0, bw, bot - top + 1, col);
        } else if (i) {
            C2D_DrawLine(x - step, Y(view[i - 1].c), orange, x, Y(view[i].c), orange, 2, 0);
        }
    }
    #undef Y
}

static void button(int x, int y, int w, const char *label, int on) {
    C2D_DrawRectSolid(x, y, 0, w, 44,
        on ? C2D_Color32(247, 147, 26, 255) : C2D_Color32(45, 50, 65, 255));
    text(x + 12, y + 12, 0.6f, C2D_Color32(255, 255, 255, 255), label);
}

static void draw_bottom(void) {
    u32 grey = C2D_Color32(160, 165, 180, 255);
    for (int i = 0; i < 4; i++) button(10 + i * 76, 30, 70, ranges[i].name, i == range);
    button(10, 90, 144, "Candles", candles);
    button(166, 90, 144, "Line", !candles);
    text(10, 160, 0.5f, grey, status);
    text(10, 190, 0.45f, grey, "L/R: range   X: chart type   Y: refresh");
    text(10, 208, 0.45f, grey, "START: exit      Data: Kraken");
}

static void frame(C3D_RenderTarget *top, C3D_RenderTarget *bot) {
    u32 bg = C2D_Color32(16, 18, 28, 255);
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_TextBufClear(tbuf);
    C2D_TargetClear(top, bg); C2D_SceneBegin(top); draw_top();
    C2D_TargetClear(bot, bg); C2D_SceneBegin(bot); draw_bottom();
    C3D_FrameEnd(0);
}

int main(void) {
    gfxInitDefault();
    romfsInit();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    C3D_RenderTarget *top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget *bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    tbuf = C2D_TextBufNew(4096);

    sslcInit(0);
    socbuf = memalign(0x1000, 0x100000);
    int online = socbuf && R_SUCCEEDED(socInit(socbuf, 0x100000));
    if (online) curl_global_init(CURL_GLOBAL_DEFAULT);
    else snprintf(status, sizeof status, "Network setup failed");

    int want = online;
    u64 last = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & KEY_START) break;
        int r = range;
        if (k & KEY_R) r = (range + 1) % 4;
        if (k & KEY_L) r = (range + 3) % 4;
        if (k & KEY_X) candles = !candles;
        if (k & KEY_Y) want = online;
        if (k & KEY_TOUCH) {
            touchPosition t;
            hidTouchRead(&t);
            if (t.py >= 30 && t.py < 74 && t.px >= 10 && t.px < 310) r = (t.px - 10) / 76;
            if (t.py >= 90 && t.py < 134) candles = t.px < 160;
        }
        if (r != range) {
            range = r; nraw = nview = 0; want = online;
            if (online) snprintf(status, sizeof status, "Loading...");
        }
        if (online && osGetTime() - last > REFRESH_MS) want = 1;
        frame(top, bot);
        if (want) {
            frame(top, bot); /* show "Loading..." before the blocking request */
            fetch();
            last = osGetTime();
            want = 0;
        }
    }

    if (online) { curl_global_cleanup(); socExit(); }
    free(socbuf);
    sslcExit();
    C2D_TextBufDelete(tbuf);
    C2D_Fini(); C3D_Fini(); romfsExit(); gfxExit();
    return 0;
}
