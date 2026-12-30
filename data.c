#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "data.h"

static double num(json_t *row, int i) {
    const char *s = json_string_value(json_array_get(row, i));
    return s ? atof(s) : 0;
}

int parse_ohlc(const char *json, Candle *out, int keep, char *err, size_t errlen) {
    json_error_t je;
    json_t *root = json_loads(json, 0, &je);
    if (!root) { snprintf(err, errlen, "Bad reply from server"); return -1; }
    const char *e = json_string_value(json_array_get(json_object_get(root, "error"), 0));
    if (e) { snprintf(err, errlen, "%s", e); json_decref(root); return -1; }

    json_t *rows = NULL, *v; const char *k;
    json_object_foreach(json_object_get(root, "result"), k, v)
        if (json_is_array(v)) rows = v;
    int total = (int)json_array_size(rows);
    if (total < 1) { snprintf(err, errlen, "No price data"); json_decref(root); return -1; }

    int n = total < keep ? total : keep;
    for (int i = 0; i < n; i++) {
        json_t *r = json_array_get(rows, total - n + i);
        out[i] = (Candle){ json_integer_value(json_array_get(r, 0)), num(r, 1), num(r, 2), num(r, 3), num(r, 4) };
    }
    json_decref(root);
    return n;
}

int merge(Candle *have, int n, int cap, const Candle *in, int m) {
    for (int i = 0; i < m; i++) {
        if (n && in[i].t < have[n - 1].t) {
            for (int j = n - 2; j >= 0; j--)
                if (have[j].t == in[i].t) { have[j] = in[i]; break; }
        } else if (n && in[i].t == have[n - 1].t) {
            have[n - 1] = in[i];
        } else {
            if (n == cap) { memmove(have, have + 1, (n - 1) * sizeof *have); n--; }
            have[n++] = in[i];
        }
    }
    return n;
}

static double val(json_t *v) {
    if (json_is_string(v)) return atof(json_string_value(v));
    return json_is_number(v) ? json_number_value(v) : 0;
}

double parse_quote(const char *json) {
    json_error_t je;
    json_t *root = json_loads(json, 0, &je);
    double b = val(json_object_get(root, "bid")), a = val(json_object_get(root, "ask"));
    json_decref(root);
    return b > 0 && a > 0 ? (a + b) / 2 : 0;
}

long long utc_seconds(const char *s) {
    int y, mo, d, h, mi, se;
    if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    y -= mo <= 2;
    int era = y / 400, yoe = y - era * 400;
    int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097LL + doe - 719468;
    return days * 86400 + h * 3600 + mi * 60 + se;
}

static int by_strike(const void *a, const void *b) {
    double x = ((const Market *)a)->strike, y = ((const Market *)b)->strike;
    return (x > y) - (x < y);
}

int parse_markets(const char *json, long long now, Market *out, int max) {
    json_error_t je;
    json_t *root = json_loads(json, 0, &je);
    json_t *list = json_object_get(root, "markets"), *m;
    if (!json_is_array(list)) { json_decref(root); return -1; }
    long long soonest = 0;
    size_t i;
    json_array_foreach(list, i, m) {
        long long c = utc_seconds(json_string_value(json_object_get(m, "close_time")));
        if (c > now && (!soonest || c < soonest)) soonest = c;
    }
    int n = 0;
    json_array_foreach(list, i, m) {
        long long c = utc_seconds(json_string_value(json_object_get(m, "close_time")));
        if (!soonest || c != soonest || n == max) continue;
        const char *tk = json_string_value(json_object_get(m, "ticker"));
        out[n] = (Market){ val(json_object_get(m, "floor_strike")),
                             val(json_object_get(m, "yes_bid_dollars")),
                             val(json_object_get(m, "yes_ask_dollars")), c, "" };
        snprintf(out[n].ticker, sizeof out[n].ticker, "%s", tk ? tk : "");
        n++;
    }
    json_decref(root);
    qsort(out, n, sizeof *out, by_strike);
    return n;
}

static int by_value(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

double median(double *v, int n) {
    if (n < 1) return 0;
    qsort(v, n, sizeof *v, by_value);
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

static double best_price(json_t *side) {
    double best = 0;
    size_t i;
    json_t *level;
    json_array_foreach(side, i, level) {
        double p = val(json_array_get(level, 0));
        if (p > best) best = p;
    }
    return best;
}

int parse_book(const char *json, double *yes_bid, double *no_bid) {
    json_error_t je;
    json_t *root = json_loads(json, 0, &je);
    json_t *book = json_object_get(root, "orderbook_fp");
    if (!json_is_object(book)) { json_decref(root); return 0; }
    *yes_bid = best_price(json_object_get(book, "yes_dollars"));
    *no_bid = best_price(json_object_get(book, "no_dollars"));
    json_decref(root);
    return 1;
}

typedef struct { long long close; char dir; } Result;
static int newest_first(const void *a, const void *b) {
    long long x = ((const Result *)a)->close, y = ((const Result *)b)->close;
    return (y > x) - (y < x);
}

int parse_past(const char *json, char *out, int max) {
    json_error_t je;
    json_t *root = json_loads(json, 0, &je);
    json_t *list = json_object_get(root, "markets"), *m;
    if (!json_is_array(list)) { json_decref(root); return -1; }
    Result r[32];
    int n = 0;
    size_t i;
    json_array_foreach(list, i, m) {
        const char *res = json_string_value(json_object_get(m, "result"));
        if (n == 32 || !res || (strcmp(res, "yes") && strcmp(res, "no"))) continue;
        r[n++] = (Result){ utc_seconds(json_string_value(json_object_get(m, "close_time"))),
                           res[0] == 'y' ? 'U' : 'D' };
    }
    json_decref(root);
    qsort(r, n, sizeof *r, newest_first);
    if (n > max) n = max;
    for (int k = 0; k < n; k++) out[k] = r[n - 1 - k].dir;
    return n;
}
