#pragma once
#include <stddef.h>
typedef struct { long long t; double o, h, l, c; } Candle;
typedef struct { double strike, yes_bid, yes_ask; long long close; char ticker[48]; } Market;

/* Parse a Kraken OHLC reply, keeping the newest `keep` candles. Returns count, -1 on error. */
int parse_ohlc(const char *json, Candle *out, int keep, char *err, size_t errlen);
/* Fold newer candles into have[] (both oldest first), dropping the oldest past cap. Returns count. */
int merge(Candle *have, int n, int cap, const Candle *in, int m);
/* Mid of the "bid"/"ask" fields (Coinbase, Bitstamp, Gemini). Returns 0 on error. */
double parse_quote(const char *json);
/* Kalshi markets reply: the strikes of the soonest close after `now`, sorted. -1 on error. */
int parse_markets(const char *json, long long now, Market *out, int max);
/* "2026-12-29T20:45:00Z" to Unix seconds, 0 on error. */
long long utc_seconds(const char *s);
double median(double *v, int n);
/* Best (highest) Yes and No bids in a Kalshi orderbook reply; 0 if a side is empty. */
/* Results of the newest `max` finished markets, oldest first: 'U' or 'D'. Returns count, -1 on error. */
int parse_past(const char *json, char *out, int max);
int parse_book(const char *json, double *yes_bid, double *no_bid);
