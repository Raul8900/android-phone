/* Progressive disk cache for single-file HTTP/HTTPS streams (debrid, direct links).
   Routes the playing stream through a local loopback range server (http://127.0.0.1:<port>/v/<id>/...)
   backed by an unlinked sparse temporary file. One kept-alive producer is the sole writer into storage
   (pivoting immediately on uncached seeks, bounding read-ahead on metered mobile data, and evicting
   far-behind/far-ahead pages via lock-free hole-punching when over budget). Main playback and bounded
   keyframe/header probes (including multipart/byteranges for seek previews) read from disk with
   zero network round-trips once cached, and never interrupt or fragment the producer stream. */
#ifndef SB_VCACHE_H
#define SB_VCACHE_H

typedef struct {
  int active;
  long long size, cached;      /* total file size and cached bytes on disk */
  double rateBps;              /* recent cache fill rate (bytes/s) */
  int complete;                /* 1 when the whole file is cached on disk */
  int pausedMobile;            /* 1 when ahead-of-playhead fill is paused on mobile data */
  int nrg;
  float rg[32][2];             /* normalized [0..1] cached byte intervals for UI */
} VcacheStats;

/* Main-thread only APIs: */
void vcache_init(void);              /* startup setup + background sweep of crash leftovers */
void vcache_shutdown(void);          /* closes active session and reclaims its temporary cache file */
void vcache_tick(void);              /* periodic refresh of store settings & Wi-Fi state */
void vcache_settings_changed(void);  /* live update when user changes videoCache / videoCacheMobile */
/* Opens a new cache session for an HTTP/HTTPS stream (closing any earlier one).
   reqHdrs: optional extra request headers ("Name: value\n..."), or NULL.
   knownSize: optional hint in bytes (0 if unknown). Returns 1 and writes local loopback URL into outUrl. */
int  vcache_open(const char *url, const char *reqHdrs, long long knownSize, char *outUrl, int cap);
void vcache_close(void);

/* Thread-safe query & push-notification APIs: */
int       vcache_mode(void);            /* 0 off, 1 smart (2 GB), 2 large (4 GB), 3 full film */
int       vcache_on_wifi(void);         /* 1 on Wi-Fi/ethernet/unmetered, 0 on metered cellular */
int       vcache_metered(void);         /* 1 when on metered cellular without mobile-cache override */
void      vcache_on_network_change(int online, int onWifi); /* push hook from Android ConnectivityManager */
void      vcache_set_background(int pausedBg);              /* suspend background prefetch while non-PiP stopped */
int       vcache_active(void);
int       vcache_stats(VcacheStats *out);
int       vcache_has_frac(double frac); /* 1 if at least 2 MB (or to EOF) starting at frac [0..1] is cached */
int       vcache_has_range(long long off, long long minBytes); /* exact byte-offset cache check (immune to VBR skew) */
long long vcache_ahead_bytes(void);     /* contiguous cached bytes ahead of active playPos (-1 if inactive) */
int       vcache_starving(void);        /* 1 if foreground playback is waiting on uncached bytes or backing off */
#endif
