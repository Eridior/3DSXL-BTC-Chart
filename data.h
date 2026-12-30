#pragma once
#include <stddef.h>
typedef struct { double o, h, l, c; } Candle;
/* Parse a Kraken OHLC reply, keeping the newest `keep` candles. Returns count, -1 on error. */
int parse_ohlc(const char *json, Candle *out, int keep, char *err, size_t errlen);
/* Merge n candles into at most maxout. Returns new count. */
int bucket(const Candle *in, int n, Candle *out, int maxout);
