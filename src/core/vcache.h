/* Progressive disk cache for single-file HTTP/HTTPS streams (debrid, direct links).
   Routes the playing stream through a local loopback range server (http://127.0.0.1:<port>/v/<id>/...)
   backed by an unlinked sparse temporary file. One kept-alive producer is the sole writer into storage
   (pivoting immediately on uncached seeks, bounding read-ahead on metered mobile data, and evicting
   far-behind/far-ahead pages via hole-punching when over budget). Main playback and bounded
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

void vcache_init(void);              /* startup setup + background sweep of crash leftovers (main thread) */
void vcache_shutdown(void);          /* closes active session and reclaims its temporary cache file (main thread) */
void vcache_tick(void);              /* main-thread 1 Hz refresh of Wi-Fi / metered state */
int  vcache_mode(void);              /* 0 off, 1 smart (2 GB), 2 large (4 GB), 3 full film (thread-safe) */
int  vcache_on_wifi(void);           /* 1 on Wi-Fi/ethernet, 0 on mobile data (thread-safe atomic snapshot) */
int  vcache_metered(void);           /* 1 when on metered mobile data without mobile-cache override (thread-safe) */
void vcache_settings_changed(void);  /* live update when user changes videoCache / videoCacheMobile (main thread) */
/* Opens a new cache session for an HTTP/HTTPS stream (closing any earlier one). Main thread only.
   reqHdrs: optional extra request headers ("Name: value\n..."), or NULL.
   knownSize: optional hint in bytes (0 if unknown). Returns 1 and writes local loopback URL into outUrl. */
int  vcache_open(const char *url, const char *reqHdrs, long long knownSize, char *outUrl, int cap);
void vcache_close(void);
int  vcache_active(void);
int  vcache_stats(VcacheStats *out);
int  vcache_has_frac(double frac);   /* 1 if at least 2 MB (or to EOF) starting at frac [0..1] is cached */
#endif
