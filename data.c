#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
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
    if (total < 2) { snprintf(err, errlen, "No price data"); json_decref(root); return -1; }

    int n = total < keep ? total : keep;
    for (int i = 0; i < n; i++) {
        json_t *r = json_array_get(rows, total - n + i);
        out[i] = (Candle){ num(r, 1), num(r, 2), num(r, 3), num(r, 4) };
    }
    json_decref(root);
    return n;
}

int bucket(const Candle *in, int n, Candle *out, int maxout) {
    int m = n < maxout ? n : maxout;
    for (int i = 0; i < m; i++) {
        int a = i * n / m, b = (i + 1) * n / m;
        Candle c = in[a];
        for (int j = a + 1; j < b; j++) {
            if (in[j].h > c.h) c.h = in[j].h;
            if (in[j].l < c.l) c.l = in[j].l;
            c.c = in[j].c;
        }
        out[i] = c;
    }
    return m;
}
