#include <3ds.h>
#include <citro2d.h>
#include <curl/curl.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "data.h"

#define SHOWN 60
#define NRANGE 8
#define REFRESH_NS 1000000000LL

typedef struct { const char *name; int interval; } Range;
static const Range ranges[NRANGE] = {
    {"1m", 1}, {"5m", 5}, {"15m", 15}, {"30m", 30},
    {"1H", 60}, {"4H", 240}, {"1D", 1440}, {"1W", 10080}
};

enum { KRAKEN, COINBASE, BITSTAMP, GEMINI, KALSHI, BOOK, PAST, NSRC };
#define MAXM 512

/* Shared between the screen loop and the network thread, guarded by lock. */
static LightLock lock;
static Candle view[SHOWN];
static int nview, range = 0;
static Market mkts[MAXM];
static int nmkts, hourly = 0, shift = 0; /* shift: strikes away from the nearest */
static double estimate, avg60_sum;
static int nquotes, avg60_n;
static long long clock_skew; /* real UTC minus the 3DS clock, in ms */
static char book_ticker[48];
static double book_yes, book_no;
static u64 book_at;
static int up[NSRC];
static char past[4];
static int npast;
static char status[128] = "Loading...";
static volatile int quit, refresh_now;
static u32 *socbuf;

static const char *names[] = {"Kraken", "Coinbase", "Bitstamp", "Gemini", "Kalshi"};

static long long utc_now(void) {
    return clock_skew ? ((long long)osGetTime() + clock_skew) / 1000 : (long long)time(NULL);
}

typedef struct { char *p; size_t n; } Buf;
static size_t on_data(void *d, size_t s, size_t m, void *u) {
    Buf *b = u; size_t len = s * m;
    if (b->n + len > 2 * 1024 * 1024) return 0;
    char *p = realloc(b->p, b->n + len + 1);
    if (!p) return 0;
    b->p = p; memcpy(p + b->n, d, len); b->n += len; p[b->n] = 0;
    return len;
}

static size_t on_header(char *d, size_t s, size_t n, void *u) {
    size_t len = s * n;
    if (len > 6 && len < 64 && !strncasecmp(d, "date:", 5)) {
        char tmp[64];
        memcpy(tmp, d + 5, len - 5); tmp[len - 5] = 0;
        time_t t = curl_getdate(tmp, NULL);
        /* Cached or slow replies carry old dates, so only ever move forward. */
        long long skew = (long long)t * 1000 - (long long)osGetTime();
        if (t > 0 && (!clock_skew || skew > clock_skew)) clock_skew = skew;
    }
    return len;
}

static const Market *picked(void);

/* Every source runs on its own schedule, so a slow one never holds up the rest. */
static void network(void *arg) {
    CURLM *multi = curl_multi_init();
    CURL *h[NSRC];
    Buf buf[NSRC] = {{0}};
    int busy[NSRC] = {0};
    u64 due[NSRC] = {0}, sent_at[NSRC] = {0}, quote_at[4] = {0};
    double quote[4] = {0};
    static const char *quote_url[NSRC] = {
        [COINBASE] = "https://api.exchange.coinbase.com/products/BTC-USD/ticker",
        [BITSTAMP] = "https://www.bitstamp.net/api/v2/ticker/btcusd/",
        [GEMINI] = "https://api.gemini.com/v1/pubticker/btcusd",
    };
    for (int i = 0; i < NSRC; i++) {
        h[i] = curl_easy_init();
        curl_easy_setopt(h[i], CURLOPT_USERAGENT, "3ds-btc-ticker/1.4");
        curl_easy_setopt(h[i], CURLOPT_CAINFO, "romfs:/cacert.pem");
        curl_easy_setopt(h[i], CURLOPT_TIMEOUT, i >= KALSHI ? 3L : 6L);
        curl_easy_setopt(h[i], CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(h[i], CURLOPT_WRITEFUNCTION, on_data);
        curl_easy_setopt(h[i], CURLOPT_WRITEDATA, &buf[i]);
        if (i == KRAKEN || i >= KALSHI) curl_easy_setopt(h[i], CURLOPT_HEADERFUNCTION, on_header);
        if (quote_url[i]) curl_easy_setopt(h[i], CURLOPT_URL, quote_url[i]);
    }

    static Candle got[SHOWN];
    static Market gotm[MAXM];
    int have = -1;              /* which range view[] currently holds */
    int sent_range = 0, sent_hourly = 0;
    long long sent_since = 0;
    char sent_ticker[48] = "";

    while (!quit) {
        u64 now_ms = osGetTime();
        if (refresh_now) { due[KRAKEN] = due[KALSHI] = due[BOOK] = 0; refresh_now = 0; }

        for (int i = 0; i < NSRC; i++) {
            if (busy[i] || now_ms < due[i]) continue;
            char url[220];
            LightLock_Lock(&lock);
            if (i == KRAKEN) {
                sent_range = range;
                sent_since = (have == range && nview)
                    ? view[nview - 1].t - ranges[range].interval * 60LL : 0;
                int len = snprintf(url, sizeof url,
                    "https://api.kraken.com/0/public/OHLC?pair=XBTUSD&interval=%d",
                    ranges[range].interval);
                if (sent_since) snprintf(url + len, sizeof url - len, "&since=%lld", sent_since);
                curl_easy_setopt(h[i], CURLOPT_URL, url);
            } else if (i == KALSHI) {
                sent_hourly = hourly;
                long long now = utc_now();
                if (hourly)
                    snprintf(url, sizeof url, "https://api.elections.kalshi.com/trade-api/v2/markets"
                        "?series_ticker=KXBTCD&limit=500&min_close_ts=%lld&max_close_ts=%lld",
                        now, now + 3660);
                else
                    snprintf(url, sizeof url, "https://api.elections.kalshi.com/trade-api/v2/markets"
                        "?series_ticker=KXBTC15M&status=open&limit=5");
                curl_easy_setopt(h[i], CURLOPT_URL, url);
            } else if (i == PAST) {
                if (hourly) { LightLock_Unlock(&lock); continue; }
                long long now = utc_now();
                snprintf(url, sizeof url, "https://api.elections.kalshi.com/trade-api/v2/markets"
                    "?series_ticker=KXBTC15M&limit=20&min_close_ts=%lld&max_close_ts=%lld",
                    now - 7200, now);
                curl_easy_setopt(h[i], CURLOPT_URL, url);
            } else if (i == BOOK) {
                const Market *mk = picked();
                if (!mk || !mk->ticker[0]) { LightLock_Unlock(&lock); continue; }
                snprintf(sent_ticker, sizeof sent_ticker, "%s", mk->ticker);
                snprintf(url, sizeof url, "https://api.elections.kalshi.com/trade-api/v2/markets/"
                    "%s/orderbook", sent_ticker);
                curl_easy_setopt(h[i], CURLOPT_URL, url);
            }
            LightLock_Unlock(&lock);
            buf[i] = (Buf){0};
            curl_multi_add_handle(multi, h[i]);
            busy[i] = 1;
            sent_at[i] = now_ms;
        }

        int running = 0;
        curl_multi_perform(multi, &running);

        CURLMsg *msg;
        int left;
        while ((msg = curl_multi_info_read(multi, &left))) {
            if (msg->msg != CURLMSG_DONE) continue;
            int i = 0;
            while (i < NSRC - 1 && msg->easy_handle != h[i]) i++;
            CURLcode result = msg->data.result;
            curl_multi_remove_handle(multi, h[i]); /* msg is invalid after this */
            busy[i] = 0;

            long code = 0;
            curl_easy_getinfo(h[i], CURLINFO_RESPONSE_CODE, &code);
            const char *body = buf[i].p ? buf[i].p : "";
            char err[96] = "";
            int ok = 0, n = 0;
            double q = 0, yb = 0, nb = 0;
            char dirs[4];

            if (result != CURLE_OK)
                snprintf(err, sizeof err, "%s", curl_easy_strerror(result));
            else if (code >= 400)
                snprintf(err, sizeof err, "HTTP %ld%s", code, code == 429 ? " rate limit" : "");
            else if (i == KRAKEN)
                ok = (n = parse_ohlc(body, got, SHOWN, err, sizeof err)) > 0;
            else if (i == KALSHI)
                ok = (n = parse_markets(body, utc_now(), gotm, MAXM)) >= 0;
            else if (i == PAST)
                ok = (n = parse_past(body, dirs, 4)) >= 0;
            else if (i == BOOK)
                ok = parse_book(body, &yb, &nb);
            else
                ok = (q = parse_quote(body)) > 0;
            if (!ok && !err[0]) snprintf(err, sizeof err, "Bad reply");
            free(buf[i].p);
            buf[i] = (Buf){0};

            LightLock_Lock(&lock);
            up[i >= KALSHI ? KALSHI : i] = ok ? 1 : -1;
            if (i == KRAKEN) {
                if (ok && sent_range == range && (!sent_since || nview)) {
                    if (!sent_since) nview = 0;
                    nview = merge(view, nview, SHOWN, got, n);
                    have = range;
                    q = got[n - 1].c;
                    time_t t = time(NULL);
                    strftime(status, sizeof status, "Live  %H:%M:%S", localtime(&t));
                } else if (!ok) {
                    snprintf(status, sizeof status, "%s", err);
                } else {
                    have = -1;
                }
            } else if (i == KALSHI && ok && sent_hourly == hourly) {
                memcpy(mkts, gotm, n * sizeof *gotm);
                nmkts = n;
            } else if (i == PAST && ok) {
                memcpy(past, dirs, n);
                npast = n;
            } else if (i == BOOK && ok) {
                memcpy(book_ticker, sent_ticker, sizeof book_ticker);
                book_yes = yb; book_no = nb;
                book_at = sent_at[i];
            }
            if (i < KALSHI && ok && q > 0) { quote[i] = q; quote_at[i] = osGetTime(); }
            LightLock_Unlock(&lock);

            /* Orderbook (Up/Down) twice a second; the market list only supplies the
             * target and ticker. Back off if refused, but retry timeouts quickly. */
            u64 wait = 1000;
            if (i == BOOK) wait = 500;
            if (i == PAST) wait = 10000;
            if (i == KALSHI) {
                const Market *mk;
                LightLock_Lock(&lock);
                mk = picked();
                wait = !mk || mk->strike <= 0 ? 1000 : sent_hourly ? 10000 : 5000;
                LightLock_Unlock(&lock);
            }
            if (!ok) wait = code >= 400 ? 5000 : 1000;
            due[i] = sent_at[i] + wait;
        }

        /* Estimate from whatever answered in the last 5 seconds. */
        double fresh[4];
        int nq = 0;
        for (int i = 0; i < 4; i++)
            if (quote_at[i] && osGetTime() - quote_at[i] < 5000) fresh[nq++] = quote[i];
        LightLock_Lock(&lock);
        if (nq) estimate = median(fresh, nq);
        nquotes = nq;
        LightLock_Unlock(&lock);

        if (running) curl_multi_wait(multi, NULL, 0, 20, NULL);
        svcSleepThread(10000000);
    }
    for (int i = 0; i < NSRC; i++) {
        if (busy[i]) curl_multi_remove_handle(multi, h[i]);
        free(buf[i].p);
        curl_easy_cleanup(h[i]);
    }
    curl_multi_cleanup(multi);
}

/* One sample for each second of the final minute. Runs in the screen loop,
 * so a slow request can't make it skip. */
static void sample_average(void) {
    static long long close = 0, last = 0;
    LightLock_Lock(&lock);
    long long c = nmkts ? mkts[0].close : 0, t = utc_now();
    if (c && c != close && t < c) { close = c; last = 0; avg60_sum = 0; avg60_n = 0; }
    if (nquotes && close && t >= close - 60 && t < close && t != last) {
        avg60_sum += estimate; avg60_n++; last = t;
    }
    LightLock_Unlock(&lock);
}

static C2D_TextBuf tbuf;
static void text(float x, float y, float size, u32 color, const char *s) {
    C2D_Text t;
    C2D_TextParse(&t, tbuf, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, size, size, color);
}

/* The 15m market, or the hourly strike nearest the price (moved by shift). */
static const Market *picked(void) {
    if (!nmkts || mkts[0].close <= utc_now()) return NULL;
    double p = estimate ? estimate : nview ? view[nview - 1].c : 0;
    int best = 0;
    for (int i = 1; i < nmkts; i++)
        if (fabs(mkts[i].strike - p) < fabs(mkts[best].strike - p)) best = i;
    if (hourly) best += shift;
    if (best < 0) best = 0;
    if (best >= nmkts) best = nmkts - 1;
    return &mkts[best];
}

static void draw_top(void) {
    u32 white = C2D_Color32(235, 235, 235, 255), grey = C2D_Color32(120, 125, 140, 255);
    u32 green = C2D_Color32(40, 200, 120, 255), red = C2D_Color32(235, 70, 80, 255);
    u32 orange = C2D_Color32(247, 147, 26, 255);
    char s[64];
    snprintf(s, sizeof s, "BTC / USD   %s candles", ranges[range].name);
    text(8, 4, 0.55f, orange, s);
    if (up[KRAKEN] < 0) {
        C2D_DrawRectSolid(248, 3, 0, 148, 18, red);
        text(254, 4, 0.5f, white, "KRAKEN REJECTED");
    }
    if (!nview) { text(8, 110, 0.55f, white, status); return; }

    double price = nquotes ? estimate : view[nview - 1].c;
    const Market *mk = picked();
    snprintf(s, sizeof s, "$%.2f", price);
    text(8, 20, 0.9f, white, s);
    if (mk) {
        long long left = mk->close - utc_now();
        snprintf(s, sizeof s, "%lld:%02lld", left / 60, left % 60);
        text(330, 22, 0.8f, left <= 60 ? red : white, s);
        if (mk->strike > 0) {
            double d = price - mk->strike;
            snprintf(s, sizeof s, "%+.2f", d);
            text(225, 24, 0.75f, d >= 0 ? green : red, s);
        }
    }

    double lo = view[0].l, hi = view[0].h;
    for (int i = 1; i < nview; i++) {
        if (view[i].l < lo) lo = view[i].l;
        if (view[i].h > hi) hi = view[i].h;
    }
    double target = mk ? mk->strike : 0;
    if (target > 0) { /* keep the target line on screen */
        if (target < lo) lo = target;
        if (target > hi) hi = target;
    }
    if (hi <= lo) hi = lo + 1;
    const float x0 = 6, w = 330, y0 = 64, h = 168;
    #define Y(v) (y0 + h - (float)(((v) - lo) / (hi - lo)) * h)
    for (int g = 0; g <= 4; g++) {
        double v = lo + (hi - lo) * g / 4;
        C2D_DrawRectSolid(x0, Y(v), 0, w, 1, C2D_Color32(45, 50, 65, 255));
        snprintf(s, sizeof s, "%.0f", v);
        text(x0 + w + 4, Y(v) - 6, 0.4f, grey, s);
    }
    float step = w / SHOWN;
    for (int i = 0; i < nview; i++) {
        float x = x0 + i * step + step / 2;
        u32 col = view[i].c >= view[i].o ? green : red;
        float top = Y(view[i].o > view[i].c ? view[i].o : view[i].c);
        float bot = Y(view[i].o > view[i].c ? view[i].c : view[i].o);
        C2D_DrawRectSolid(x - 0.5f, Y(view[i].h), 0, 1, Y(view[i].l) - Y(view[i].h) + 1, col);
        C2D_DrawRectSolid(x - (step - 1) / 2, top, 0, step - 1, bot - top + 1, col);
    }
    if (target > 0) {
        u32 yellow = C2D_Color32(255, 215, 60, 255);
        for (float x = x0; x < x0 + w; x += 10)
            C2D_DrawRectSolid(x, Y(target), 0, 6, 1.5f, yellow);
        snprintf(s, sizeof s, "%.2f", target);
        text(x0 + 2, Y(target) - 12, 0.4f, yellow, s);
    }
    #undef Y
}

static void button(int x, int y, int w, int h, const char *label, int on) {
    C2D_DrawRectSolid(x, y, 0, w, h,
        on ? C2D_Color32(247, 147, 26, 255) : C2D_Color32(45, 50, 65, 255));
    text(x + 10, y + h / 2 - 9, 0.55f, C2D_Color32(255, 255, 255, 255), label);
}

static void draw_bottom(void) {
    u32 grey = C2D_Color32(160, 165, 180, 255), white = C2D_Color32(235, 235, 235, 255);
    u32 green = C2D_Color32(40, 200, 120, 255), red = C2D_Color32(235, 70, 80, 255);
    char s[128];
    for (int i = 0; i < NRANGE; i++)
        button(10 + (i % 4) * 76, 4 + (i / 4) * 36, 70, 32, ranges[i].name, i == range);
    button(10, 78, 146, 30, "Kalshi 15 min", !hourly);
    button(164, 78, 146, 30, "Kalshi hourly", hourly);

    const Market *mk = picked();
    if (mk && mk->strike > 0) {
        snprintf(s, sizeof s, "%s $%.2f", hourly ? "Strike" : "Target", mk->strike);
        text(10, 114, 0.55f, white, s);
        /* Up costs 1 - best No bid; Down costs 1 - best Yes bid. Prefer the live book. */
        int live = !strcmp(book_ticker, mk->ticker) && osGetTime() - book_at < 5000;
        double upc = live ? (book_no > 0 ? 1 - book_no : 0) : mk->yes_ask;
        double yb = live ? book_yes : mk->yes_bid;
        if (upc > 0 && upc < 1) snprintf(s, sizeof s, "Up %.1fc", upc * 100);
        else snprintf(s, sizeof s, "Up --");
        text(10, 132, 0.6f, green, s);
        if (yb > 0 && yb < 1) snprintf(s, sizeof s, "Down %.1fc", (1 - yb) * 100);
        else snprintf(s, sizeof s, "Down --");
        text(130, 132, 0.6f, red, s);
        if (!live) text(255, 135, 0.45f, grey, "delayed");
    } else {
        text(10, 114, 0.55f, grey, "Waiting for Kalshi market...");
    }
    if (avg60_n) {
        snprintf(s, sizeof s, "Final-minute avg $%.2f (%d/60)", avg60_sum / avg60_n, avg60_n);
        text(10, 150, 0.5f, C2D_Color32(255, 215, 60, 255), s);
    }

    for (int i = 0; i <= KALSHI; i++) {
        int x = 8 + i * 63;
        C2D_DrawRectSolid(x, 173, 0, 7, 7, up[i] > 0 ? green : up[i] < 0 ? red : grey);
        text(x + 10, 170, 0.38f, grey, names[i]);
    }
    /* Past results, newest on the right and brightest. */
    if (!hourly && npast) {
        text(10, 192, 0.55f, grey, "Past");
        for (int i = 0; i < npast; i++) {
            float x = 62 + i * 24, y = 195;
            u32 a = 255 - (npast - 1 - i) * 45;
            if (past[i] == 'U') {
                u32 col = C2D_Color32(40, 200, 120, a);
                C2D_DrawTriangle(x, y + 12, col, x + 16, y + 12, col, x + 8, y, col, 0);
            } else {
                u32 col = C2D_Color32(235, 70, 80, a);
                C2D_DrawTriangle(x, y, col, x + 16, y, col, x + 8, y + 12, col, 0);
            }
        }
    }
    text(10, 224, 0.38f, grey, hourly ? "L/R frame  A market  Up/Down strike  Y refresh"
                                      : "L/R frame  A market  Y refresh");
}

static void frame(C3D_RenderTarget *top, C3D_RenderTarget *bot) {
    u32 bg = C2D_Color32(16, 18, 28, 255);
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_TextBufClear(tbuf);
    LightLock_Lock(&lock);
    C2D_TargetClear(top, bg); C2D_SceneBegin(top); draw_top();
    C2D_TargetClear(bot, bg); C2D_SceneBegin(bot); draw_bottom();
    LightLock_Unlock(&lock);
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
    LightLock_Init(&lock);

    sslcInit(0);
    socbuf = memalign(0x1000, 0x100000);
    int online = socbuf && R_SUCCEEDED(socInit(socbuf, 0x100000));
    Thread worker = NULL;
    if (online) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        worker = threadCreate(network, NULL, 64 * 1024, prio + 1, -2, false);
    }
    if (!worker) snprintf(status, sizeof status, "Network setup failed");

    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & KEY_START) break;
        int r = range;
        if (k & KEY_R) r = (range + 1) % NRANGE;
        if (k & KEY_L) r = (range + NRANGE - 1) % NRANGE;
        if (k & KEY_Y) refresh_now = 1;
        int hr = hourly;
        if (k & KEY_A) hr = !hourly;
        if (k & KEY_DUP) shift++;
        if (k & KEY_DDOWN) shift--;
        if (shift > 20) shift = 20;
        if (shift < -20) shift = -20;
        if (k & KEY_TOUCH) {
            touchPosition t;
            hidTouchRead(&t);
            if (t.py >= 4 && t.py < 72 && t.px >= 10 && t.px < 314)
                r = (t.py >= 40 ? 4 : 0) + (t.px - 10) / 76;
            if (t.py >= 78 && t.py < 108) hr = t.px >= 160;
        }
        if (r != range) {
            LightLock_Lock(&lock);
            range = r; nview = 0;
            snprintf(status, sizeof status, "Loading...");
            LightLock_Unlock(&lock);
            refresh_now = 1;
        }
        if (hr != hourly) {
            LightLock_Lock(&lock);
            hourly = hr; nmkts = 0; shift = 0;
            LightLock_Unlock(&lock);
            refresh_now = 1;
        }
        sample_average();
        frame(top, bot);
    }

    quit = 1;
    if (worker) { threadJoin(worker, U64_MAX); threadFree(worker); }
    if (online) { curl_global_cleanup(); socExit(); }
    free(socbuf);
    sslcExit();
    C2D_TextBufDelete(tbuf);
    C2D_Fini(); C3D_Fini(); romfsExit(); gfxExit();
    return 0;
}
