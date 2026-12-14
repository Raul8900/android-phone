/* Progressive sparse disk cache for single-file HTTP/HTTPS streams (see vcache.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64 /* 32-bit Android (armeabi-v7a): 64-bit pread/pwrite/fallocate past 2 GB */
#endif
#include "core/vcache.h"
#include "core/net.h"
#include "core/store.h"
#include "platform/plat.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
_Static_assert(sizeof(off_t) == 8, "vcache requires 64-bit off_t for >2 GB media");
#ifdef __linux__
#if defined(__has_include)
#if __has_include(<linux/falloc.h>)
#include <linux/falloc.h>
#endif
#else
#include <linux/falloc.h>
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define VC_MAX_RG        256
#define VC_MAX_PARTS     32
#define VC_MAX_CLIENTS   64
#define VC_PROBE_POOL    4
#define VC_MAX_UP_PROBES 2                   /* max concurrent background upstream probe passthroughs */
#define VC_MAX_PROD_ERR  6                   /* consecutive transient upstream errors before stopping waiters */
#define VC_MAX_FILE_SIZE (1LL << 50)         /* 1 PB sanity cap: eliminates LLONG_MAX arithmetic UB */
#define VC_MB            (1024LL * 1024LL)
#define VC_PUB_WAIT_B    (16LL * 1024LL)     /* publish cadence when playback is waiting */
#define VC_PUB_FIRST_B   (32LL * 1024LL)     /* publish first 32 KB of every stretch promptly */
#define VC_PUB_BG_B      (512LL * 1024LL)    /* publish cadence during pure background fill */
#define VC_WBUF_B        (128 * 1024)        /* userspace pwrite batch buffer (8x fewer syscalls with mbedTLS) */
#define VC_IO_BUF        (128 * 1024)        /* loopback send / pread chunk size */
#define VC_PROBE_MAX_B   (64LL * VC_MB)      /* bounded metadata reads (Cues/moov/fonts/multipart) ceiling */
#define VC_CHASE_B       (2LL * VC_MB)       /* max wait-instead-of-pivot distance ahead of prodPos */
#define VC_SLICE_B       (64LL * VC_MB)      /* sliding-window stretch size when size > budget */
#define VC_MOBILE_LOW    (12LL * VC_MB)      /* mobile-data resume threshold ahead of playPos */
#define VC_MOBILE_STEP   (16LL * VC_MB)      /* mobile-data bounded fetch size (keeps TCP alive) */
#define VC_MOBILE_MAX    (28LL * VC_MB)      /* mobile-data read-ahead ceiling */
#define VC_KEEP_END      (4LL * VC_MB)       /* keep first/last 4 MB (header + Cues / moov) */
#define VC_EVICT_STEP    (64LL * VC_MB)      /* target bytes reclaimed per eviction pass */
#define VC_PUNCH_CHUNK   (8LL * VC_MB)       /* lock-free fallocate(PUNCH_HOLE) chunk size */
#define VC_HIT_MIN_B     (2LL * VC_MB)       /* contiguous bytes needed for vcache_has_frac() */
#define VC_RESERVE_MB    1536LL              /* always keep >= 1.5 GB free on phone storage */
#define VC_MP_MERGE_GAP  0LL                 /* coalesce overlapping/contiguous ranges only (zero bridge bloat) */

/* ---- main-thread & push-updated settings / network / lifecycle state (zero store_* or JNI on workers) ---- */
static int gMode = 1;            /* 0 off, 1 smart (2 GB), 2 large (4 GB), 3 full film */
static int gMobileAllow = 0;     /* videoCacheMobile */
static int gOnWifi = 1;          /* Wi-Fi / ethernet / unmetered snapshot */
static int gOnline = 1;          /* network online snapshot (brief offline roams do not look cellular) */
static int gNetPushed = 0;       /* 1 once Android ConnectivityManager pushed state directly */
static int gBgPaused = 0;        /* 1 while app is stopped in non-PiP background */
static int gStateInit = 0;       /* 1 once main thread snapshotted store values */
static int gCanPunchCache = -1;  /* cached probe_punch() result (-1 unknown, 0 no, 1 yes) */
#ifdef SB_PHONE
static double gWifiAt = -9.0;    /* main-thread only timestamp */
#endif
#ifdef VCACHE_TEST
static long long gTestReserveMb = -1;
static long long gTestBudgetMb = -1;
extern int vc_test_on_wifi(void);
#endif

static double mono_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static long long vc_reserve_mb(void) {
#ifdef VCACHE_TEST
  if (gTestReserveMb >= 0) return gTestReserveMb;
  const char *e = getenv("VC_TEST_RESERVE_MB");
  if (e && *e) {
    char *ep = NULL;
    long long v = strtoll(e, &ep, 10);
    if (ep && ep != e && v >= 0) return v;
  }
#endif
  return VC_RESERVE_MB;
}

static long long vc_align_bytes(void) {
  static long long al = 0;
  long long v = __atomic_load_n(&al, __ATOMIC_RELAXED);
  if (v > 0) return v;
  long ps = sysconf(_SC_PAGESIZE);
  v = (ps > 0 && ps > 65536L) ? (long long)ps : 65536LL; /* 64 KB aligns 4 KB, 16 KB (Android 15), and 64 KB blocks */
  __atomic_store_n(&al, v, __ATOMIC_RELAXED);
  return v;
}

static int parse_mode_str(const char *v) {
  if (!v) return 1;
  if (!strcmp(v, "off"))  return 0;
  if (!strcmp(v, "4gb"))  return 2;
  if (!strcmp(v, "full")) return 3;
  return 1;
}

/* Main thread only: snapshots store settings and throttled Wi-Fi status into atomics. */
static void vc_refresh_main_state(int forceWifi) {
  int m = parse_mode_str(store_get("videoCache", "smart"));
  int mob = store_bool("videoCacheMobile", 0) ? 1 : 0;
  __atomic_store_n(&gMode, m, __ATOMIC_RELEASE);
  __atomic_store_n(&gMobileAllow, mob, __ATOMIC_RELEASE);
  __atomic_store_n(&gStateInit, 1, __ATOMIC_RELEASE);
#ifdef SB_PHONE
  extern int pplat_on_wifi(void);
  double now = mono_s();
  int pushed = __atomic_load_n(&gNetPushed, __ATOMIC_ACQUIRE);
  if ((!pushed || forceWifi) && (forceWifi || now - gWifiAt >= 2.0 || now < gWifiAt)) {
    gWifiAt = now;
    int w = pplat_on_wifi() ? 1 : 0;
    __atomic_store_n(&gOnWifi, w, __ATOMIC_RELEASE);
  }
#elif defined(VCACHE_TEST)
  (void)forceWifi;
  if (!__atomic_load_n(&gNetPushed, __ATOMIC_ACQUIRE))
    __atomic_store_n(&gOnWifi, vc_test_on_wifi() ? 1 : 0, __ATOMIC_RELEASE);
#else
  (void)forceWifi;
  __atomic_store_n(&gOnWifi, 1, __ATOMIC_RELEASE);
#endif
}

int vcache_mode(void) {
  return __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
}

int vcache_on_wifi(void) {
#ifdef VCACHE_TEST
  if (!__atomic_load_n(&gNetPushed, __ATOMIC_ACQUIRE))
    return vc_test_on_wifi() ? 1 : 0;
#endif
  return __atomic_load_n(&gOnWifi, __ATOMIC_ACQUIRE);
}

int vcache_metered(void) {
  /* If cache is off, still treat cellular as metered so hidden videoCacheMobile never leaks */
  return !vcache_on_wifi() && (vcache_mode() <= 0 || !__atomic_load_n(&gMobileAllow, __ATOMIC_ACQUIRE));
}

void vcache_tick(void) {
  vc_refresh_main_state(0);
}

static long long free_mb_at(const char *dir) {
  struct statvfs v;
  if (statvfs(dir, &v) != 0) return -1;
  unsigned long long bs = v.f_frsize ? (unsigned long long)v.f_frsize : (unsigned long long)v.f_bsize;
  if (!bs) return -1;
  return (long long)((unsigned long long)v.f_bavail * bs / (unsigned long long)VC_MB);
}

static void cache_dir(char *out, size_t cap) {
  snprintf(out, cap, "%s/cache/vcache", store_data_dir());
}

static void ensure_cache_dir(char *out, size_t cap) {
  char p[1024];
  snprintf(p, sizeof p, "%s/cache", store_data_dir());
  mkdir(p, 0755);
  cache_dir(out, cap);
  mkdir(out, 0755);
}

static int pwrite_all_fd(int fd, const unsigned char *p, size_t n, long long off) {
  while (n > 0) {
    ssize_t k = pwrite(fd, p, n, (off_t)off);
    if (k <= 0) {
      if (k < 0 && errno == EINTR) continue;
      return 0;
    }
    p += k; n -= (size_t)k; off += k;
  }
  return 1;
}

static int punch_hole(int fd, long long off, long long len) {
  if (len <= 0) return 1;
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE) && defined(FALLOC_FL_KEEP_SIZE)
  for (;;) {
    if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)len) == 0) return 1;
    if (errno == EINTR) continue;
    return 0;
  }
#elif defined(__APPLE__) && defined(F_PUNCHHOLE)
  struct fpunchhole h;
  memset(&h, 0, sizeof h);
  h.fp_offset = (off_t)off;
  h.fp_length = (off_t)len;
  for (;;) {
    if (fcntl(fd, F_PUNCHHOLE, &h) == 0) return 1;
    if (errno == EINTR) continue;
    return 0;
  }
#else
  (void)fd; (void)off; (void)len;
  return 0;
#endif
}

static int probe_punch(int fd) {
  int cached = __atomic_load_n(&gCanPunchCache, __ATOMIC_ACQUIRE);
  if (cached >= 0) return cached;
  int ok = 0;
#if (defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE) && defined(FALLOC_FL_KEEP_SIZE)) || (defined(__APPLE__) && defined(F_PUNCHHOLE))
  long long al = vc_align_bytes();
  unsigned char z[4096];
  memset(z, 0x5a, sizeof z);
  long long total = al * 2;
  if (total > 262144LL) total = 262144LL;
  int wrote = 1;
  for (long long off = 0; off < total; off += (long long)sizeof z) {
    size_t chunk = (size_t)((total - off < (long long)sizeof z) ? (total - off) : (long long)sizeof z);
    if (!pwrite_all_fd(fd, z, chunk, off)) { wrote = 0; break; }
  }
  if (wrote) ok = punch_hole(fd, al, al);
  while (ftruncate(fd, 0) != 0 && errno == EINTR) {}
#else
  (void)fd;
#endif
  __atomic_store_n(&gCanPunchCache, ok ? 1 : 0, __ATOMIC_RELEASE);
  return ok;
}

typedef struct { long long a, b; } VcRg;

typedef struct VcSess {
  /* Strict lock order (acyclic):
     - gMu -> mu (never touches ioLock)
     - ioLock -> mu (never touches gMu)
     - probeMu (leaf lock, never nested)
     Single-writer invariant: ONLY stream_worker writes to s->fd or mutates s->rg[]. */
  pthread_mutex_t  mu;
  pthread_cond_t   cv;
  pthread_rwlock_t ioLock;     /* rdlock: pread/pwrite; wrlock: microsecond drain barrier before lock-free punch_hole */
  pthread_mutex_t  probeMu;    /* protects probePool[] only */

  int          refs;
  int          stop;           /* accessed via __atomic_* (also under mu before broadcast) */
  unsigned     id;
  char         url[4096];
  char         hdrs[512];
  char         ctype[128];
  int          fd;
  int          canPunch;
  long long    pendingAccounted; /* bytes added to gPendingFreeBytes on vcache_close() */

  /* Single-flight initial header/size discovery */
  int          initDone;
  int          initFail;
  int          initHttpStatus;
  int          rangeOk;        /* -1 unknown, 0 linear-only, 1 supports Range */
  int          multiOk;        /* -1 unknown, 0 upstream rejects/times out multipart, 1 confirmed */
  long long    size;           /* exact file size once known (frozen once initDone == 1) */

  /* Cache metadata (protected by mu; mutated ONLY by stream_worker) */
  long long    budget;
  long long    cachedBytes;    /* O(1) maintained total of rg[] */
  VcRg         rg[VC_MAX_RG];
  int          nrg;
  int          complete;

  /* Active main playback leader tracking (protected by mu) */
  unsigned     activeCids[VC_MAX_CLIENTS];
  int          nActiveCids;
  unsigned     leadCid;        /* max(activeCids): sole connection driving playPos / wantPos / seekGen */

  /* Single-producer coordination */
  long long    playPos;        /* latest lead playback cursor */
  long long    wantPos;        /* urgent uncached cursor requested by lead playback (-1 = none) */
  unsigned     wantOwner;      /* clientSeq of lead connection owning wantPos */
  unsigned     clientSeq;      /* monotonic counter for main playback connections */
  long long    prodPos;        /* current write cursor of stream_worker (-1 = idle) */
  long long    prodEnd;        /* planned end of current stream_worker stretch */
  unsigned     prodGen;        /* seekGen captured when stream_worker started current stretch */
  int          prodActive;
  int          prodErr;        /* consecutive transient upstream failures */
  int          permDead;       /* 1 on permanent 401/403/404/410 or non-Range disconnect */
  double       backoffUntil;   /* monotonic deadline of transient producer backoff */
  double       retryAfterUntil;/* monotonic deadline of server-mandated Retry-After (honored across seeks) */
  int          waiters;        /* number of readers waiting on cv (atomic) */
  int          upProbes;       /* active upstream probe fetches (protected by mu) */
  unsigned     seekGen;        /* bumped whenever playback/settings/network demand a producer pivot */
  unsigned     evictResetGen;  /* bumped by settings change to clear eviction backoff */
  int          netFresh;       /* 1 after network change/stall -> force fresh TCP/TLS on next pipe_run */
  int          pausedMobile;
  int          pausedDisk;
  double       rateBps;
  int          lastPctLog;

  /* Kept-alive probe handles (protected by probeMu) */
  NetPipe     *probePool[VC_PROBE_POOL];
  int          nProbePool;
} VcSess;

static pthread_mutex_t gMu = PTHREAD_MUTEX_INITIALIZER;
static VcSess *gCur;
static unsigned gNextId = 1;
static int gSock = -1, gPort = 0;
static int gClients = 0;               /* atomic active client_thread count */
static int gActiveSess = 0;            /* protected by gMu */
static long long gPendingFreeBytes = 0;/* protected by gMu: bytes held by closing sessions */

/* ---- range helpers (caller holds s->mu) ---- */
static void rg_recalc(VcSess *s) {
  long long tot = 0;
  for (int i = 0; i < s->nrg; i++) tot += s->rg[i].b - s->rg[i].a;
  s->cachedBytes = tot;
  s->complete = s->size > 0 && tot >= s->size;
}

static void rg_add(VcSess *s, long long a, long long b) {
  if (a < 0) a = 0;
  if (s->size > 0 && b > s->size) b = s->size;
  if (b <= a) return;
  VcRg out[VC_MAX_RG + 2];
  int n = 0, put = 0;
  for (int i = 0; i < s->nrg; i++) {
    long long s0 = s->rg[i].a, e0 = s->rg[i].b;
    if (e0 < a) {
      out[n++] = s->rg[i];
    } else if (s0 > b) {
      if (!put) { out[n++] = (VcRg){ a, b }; put = 1; }
      out[n++] = s->rg[i];
    } else {
      if (s0 < a) a = s0;
      if (e0 > b) b = e0;
    }
  }
  if (!put) out[n++] = (VcRg){ a, b };
  while (n > VC_MAX_RG) {
    int drop = 1;
    long long best = out[1].b - out[1].a;
    for (int i = 2; i < n - 1; i++) {
      long long l = out[i].b - out[i].a;
      if (l < best) { best = l; drop = i; }
    }
    memmove(&out[drop], &out[drop + 1], (size_t)(n - drop - 1) * sizeof *out);
    n--;
  }
  memcpy(s->rg, out, (size_t)n * sizeof *out);
  s->nrg = n;
  rg_recalc(s);
}

static void rg_cut(VcSess *s, long long a, long long b) {
  if (b <= a) return;
  VcRg out[VC_MAX_RG + 2];
  int m = 0;
  for (int i = 0; i < s->nrg; i++) {
    long long s0 = s->rg[i].a, e0 = s->rg[i].b;
    if (e0 <= a || s0 >= b) { out[m++] = s->rg[i]; continue; }
    if (s0 < a) out[m++] = (VcRg){ s0, a };
    if (e0 > b) out[m++] = (VcRg){ b, e0 };
  }
  while (m > VC_MAX_RG) {
    int drop = 1;
    long long best = out[1].b - out[1].a;
    for (int i = 2; i < m - 1; i++) {
      long long l = out[i].b - out[i].a;
      if (l < best) { best = l; drop = i; }
    }
    memmove(&out[drop], &out[drop + 1], (size_t)(m - drop - 1) * sizeof *out);
    m--;
  }
  memcpy(s->rg, out, (size_t)m * sizeof *out);
  s->nrg = m;
  rg_recalc(s);
}

/* End of cached interval containing pos, or -1 if pos is not cached (binary search). */
static long long rg_avail_at(const VcSess *s, long long pos) {
  int lo = 0, hi = s->nrg - 1;
  while (lo <= hi) {
    int mid = lo + (hi - lo) / 2;
    if (pos < s->rg[mid].a) hi = mid - 1;
    else if (pos >= s->rg[mid].b) lo = mid + 1;
    else return s->rg[mid].b;
  }
  return -1;
}

/* First byte >= pos that IS cached (or s->size if none ahead). */
static long long rg_next_cached(const VcSess *s, long long pos) {
  int lo = 0, hi = s->nrg - 1, ans = s->nrg;
  while (lo <= hi) {
    int mid = lo + (hi - lo) / 2;
    if (s->rg[mid].b > pos) { ans = mid; hi = mid - 1; }
    else lo = mid + 1;
  }
  if (ans < s->nrg) return s->rg[ans].a <= pos ? pos : s->rg[ans].a;
  return s->size > 0 ? s->size : -1;
}

/* Next uncached gap [gs, ge) starting at >= from.
   If wrap != 0, wraps around to [0, from) once [from, size) is full (only when whole file fits in budget). */
static int rg_next_gap_ex(const VcSess *s, long long from, int wrap, long long *gs, long long *ge) {
  if (s->size <= 0) return 0;
  if (from < 0 || from >= s->size) from = 0;
  int passes = wrap ? 2 : 1;
  for (int pass = 0; pass < passes; pass++) {
    long long p = pass == 0 ? from : 0;
    long long lim = pass == 0 ? s->size : from;
    if (p >= lim) continue;
    for (int i = 0; i < s->nrg; i++) {
      if (s->rg[i].b <= p) continue;
      if (s->rg[i].a > p) {
        *gs = p;
        *ge = s->rg[i].a < lim ? s->rg[i].a : lim;
        return *ge > *gs;
      }
      p = s->rg[i].b;
      if (p >= lim) break;
    }
    if (p < lim) { *gs = p; *ge = lim; return 1; }
  }
  return 0;
}

/* Sliding-window forward horizon ahead of playPos (caller holds s->mu). */
static long long calc_horizon(const VcSess *s, long long anchorPos) {
  long long span = (s->budget * 3) / 4;
  if (span < 32 * VC_MB && s->budget > span) span = s->budget < 32 * VC_MB ? s->budget : 32 * VC_MB;
  long long h = anchorPos + span;
  if (s->size > 0 && h > s->size) h = s->size;
  return h;
}

/* Pick an align-aligned slice [outA, outB) of at least minBytes to evict (preserving first/last VC_KEEP_END).
   - First searches behind anchorPos - guard.
   - If none found and allowAhead == 1 (background fill): ONLY evicts dead far-ahead slices BEYOND the active
     forward horizon (e.g. left over after a backward seek), eliminating forward-eviction thrash!
   - If allowAhead == 2 (urgent seek or user budget trim): may evict down to anchorPos + guard.
   Caller holds s->mu. */
static int pick_evict_slice_ex(const VcSess *s, long long anchorPos, long long wantBytes,
                               long long minBytes, int allowAhead, long long *outA, long long *outB) {
  if (!s->canPunch || s->fd < 0 || s->size <= 2 * VC_KEEP_END) return 0;
  long long al = vc_align_bytes();
  if (minBytes < al) minBytes = al;
  if (wantBytes < minBytes) wantBytes = minBytes;

  long long safeLo = VC_KEEP_END;
  long long tailLo = s->size - VC_KEEP_END;
  long long guard = 32 * VC_MB;
  if (s->budget > 0 && s->budget / 8 < guard) guard = s->budget / 8;
  if (guard < 2 * VC_MB) guard = 2 * VC_MB;
  long long safeHi = anchorPos > guard ? anchorPos - guard : safeLo;
  if (safeHi > tailLo) safeHi = tailLo;

  if (safeHi > safeLo) {
    for (int i = 0; i < s->nrg; i++) {
      long long a = s->rg[i].a < safeLo ? safeLo : s->rg[i].a;
      long long b = s->rg[i].b > safeHi ? safeHi : s->rg[i].b;
      if (a > VC_MAX_FILE_SIZE - al) continue;
      a = (a + al - 1) & ~(al - 1);
      b = b & ~(al - 1);
      if (b - a < minBytes) continue;
      if (b - a > wantBytes) b = (a + wantBytes) & ~(al - 1);
      if (b - a >= minBytes) { *outA = a; *outB = b; return 1; }
    }
  }
  if (!allowAhead) return 0;

  long long guardHi = anchorPos + guard;
  if (allowAhead == 1 && s->budget > 0) {
    long long hz = calc_horizon(s, anchorPos);
    if (hz > guardHi) guardHi = hz; /* never punch inside the active forward horizon we are filling */
  }
  for (int i = s->nrg - 1; i >= 0; i--) {
    long long a = s->rg[i].a < guardHi ? guardHi : s->rg[i].a;
    long long b = s->rg[i].b > tailLo ? tailLo : s->rg[i].b;
    if (a > VC_MAX_FILE_SIZE - al) continue;
    a = (a + al - 1) & ~(al - 1);
    b = b & ~(al - 1);
    if (b - a < minBytes) continue;
    if (b - a > wantBytes) {
      long long cand = b - wantBytes;
      long long na = cand <= VC_MAX_FILE_SIZE - al ? ((cand + al - 1) & ~(al - 1)) : a;
      if (na > a) a = na;
    }
    if (b - a >= minBytes) { *outA = a; *outB = b; return 1; }
  }
  return 0;
}

/* Lock-free hole-punch eviction via microsecond quiescent-state drain barrier.
   1. Under mu ONLY: pick [ea, eb) and immediately rg_cut(s, ea, eb) so NO future reader can select [ea, eb).
   2. Acquire & immediately release ioLock(wr): guarantees all in-flight pread()s on [ea, eb) have finished.
   3. With ZERO locks held: punch [ea, eb) in 8 MB chunks (with EINTR retry).
   Race-free because stream_worker is the sole writer to s->fd and sole caller of evict_unlocked.
   Caller must NOT hold s->mu, s->ioLock, or gMu. Returns bytes freed. */
static long long evict_unlocked(VcSess *s, long long anchorPos, long long wantBytes,
                                long long minBytes, int allowAhead) {
  long long ea = 0, eb = 0;
  int found = 0, fd = -1;

  pthread_mutex_lock(&s->mu);
  found = pick_evict_slice_ex(s, anchorPos, wantBytes, minBytes, allowAhead, &ea, &eb);
  fd = s->fd;
  if (found && fd >= 0) rg_cut(s, ea, eb);
  pthread_mutex_unlock(&s->mu);

  if (!found || fd < 0) return 0;

  /* Microsecond barrier: drains any in-flight read_cached_chunk() holding ioLock(rd) */
  pthread_rwlock_wrlock(&s->ioLock);
  pthread_rwlock_unlock(&s->ioLock);

  long long freed = 0;
  int ok = 1;
  for (long long off = ea; off < eb; off += VC_PUNCH_CHUNK) {
    long long len = eb - off;
    if (len > VC_PUNCH_CHUNK) len = VC_PUNCH_CHUNK;
    if (!punch_hole(fd, off, len)) { ok = 0; break; }
    freed += len;
  }

  if (!ok) {
    pthread_mutex_lock(&s->mu);
    s->canPunch = 0;
    pthread_mutex_unlock(&s->mu);
  }
  return freed;
}

/* Multi-slice reclaim loop for low-disk reserve recovery (avoids tripping pausedDisk on one tiny sliver). */
static long long evict_for_space(VcSess *s, long long anchorPos, long long targetBytes, int allowAhead) {
  long long total = 0;
  long long al = vc_align_bytes();
  for (int i = 0; i < 6 && total < targetBytes; i++) {
    long long want = targetBytes - total;
    if (want < VC_EVICT_STEP) want = VC_EVICT_STEP;
    long long f = evict_unlocked(s, anchorPos, want, al, allowAhead);
    if (f <= 0) break;
    total += f;
  }
  return total;
}

/* After low-disk reserve recovery, lower s->budget to match current free headroom so fitsWhole flips to
   sliding-window mode instead of wrapping around and re-downloading the holes we just punched. */
static void clamp_budget_after_low_disk(VcSess *s, const char *dir) {
  long long fr = free_mb_at(dir);
  long long res = vc_reserve_mb();
  if (fr < 0) return;
  long long headBytes = fr > res ? (fr - res) * VC_MB : 0;
  pthread_mutex_lock(&s->mu);
  long long safeBud = s->cachedBytes + headBytes;
  if (safeBud < 16 * VC_MB) safeBud = 16 * VC_MB;
  if (safeBud < s->budget) s->budget = safeBud;
  pthread_mutex_unlock(&s->mu);
}

/* ---- active main-client leader tracking (caller holds s->mu) ---- */
static void lead_add(VcSess *s, unsigned cid) {
  if (s->nActiveCids < VC_MAX_CLIENTS) s->activeCids[s->nActiveCids++] = cid;
  if (cid > s->leadCid) s->leadCid = cid;
}

static void lead_remove(VcSess *s, unsigned cid) {
  for (int i = 0; i < s->nActiveCids; i++) {
    if (s->activeCids[i] == cid) {
      s->activeCids[i] = s->activeCids[--s->nActiveCids];
      break;
    }
  }
  unsigned mx = 0;
  for (int i = 0; i < s->nActiveCids; i++) {
    if (s->activeCids[i] > mx) mx = s->activeCids[i];
  }
  s->leadCid = mx;
  if (s->wantOwner == cid) s->wantPos = -1;
}

/* ---- session lifecycle & probe pool ---- */
static void sess_drop(VcSess *s) {
  if (!s) return;
  pthread_mutex_lock(&s->mu);
  int last = --s->refs == 0;
  pthread_mutex_unlock(&s->mu);
  if (!last) return;

  for (int i = 0; i < s->nProbePool; i++) net_pipe_free(s->probePool[i]);
  if (s->fd >= 0) close(s->fd);

  pthread_mutex_lock(&gMu);
  if (s->pendingAccounted > 0) {
    gPendingFreeBytes -= s->pendingAccounted;
    if (gPendingFreeBytes < 0) gPendingFreeBytes = 0;
  }
  if (gActiveSess > 0) gActiveSess--;
  pthread_mutex_unlock(&gMu);

  pthread_mutex_destroy(&s->probeMu);
  pthread_rwlock_destroy(&s->ioLock);
  pthread_mutex_destroy(&s->mu);
  pthread_cond_destroy(&s->cv);
  free(s);
}

static VcSess *sess_by_id(unsigned id) {
  pthread_mutex_lock(&gMu);
  VcSess *s = (gCur && gCur->id == id && !__atomic_load_n(&gCur->stop, __ATOMIC_ACQUIRE)) ? gCur : NULL;
  if (s) {
    pthread_mutex_lock(&s->mu);
    s->refs++;
    pthread_mutex_unlock(&s->mu);
  }
  pthread_mutex_unlock(&gMu);
  return s;
}

static NetPipe *probe_take(VcSess *s) {
  NetPipe *p = NULL;
  pthread_mutex_lock(&s->probeMu);
  if (s->nProbePool > 0) p = s->probePool[--s->nProbePool];
  pthread_mutex_unlock(&s->probeMu);
  return p ? p : net_pipe_new();
}

static void probe_put(VcSess *s, NetPipe *p) {
  if (!p) return;
  int kept = 0;
  pthread_mutex_lock(&s->probeMu);
  if (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) && s->nProbePool < VC_PROBE_POOL) {
    s->probePool[s->nProbePool++] = p;
    kept = 1;
  }
  pthread_mutex_unlock(&s->probeMu);
  if (!kept) net_pipe_free(p);
}

/* ---- low-level I/O helpers ---- */
static int sock_closed(int fd) {
  struct pollfd p = { fd, POLLIN, 0 };
  if (poll(&p, 1, 0) <= 0) return 0;
  if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return 1;
  if (p.revents & POLLIN) {
    char b;
    ssize_t r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) return 1;
  }
  return 0;
}

/* Sends all n bytes on a socket with SO_SNDTIMEO (250 ms).
   - While stopFlag is 0: retries EAGAIN (paused player stays connected) up to maxWaitSec (0 = indefinite while open).
   - As soon as *stopFlag becomes 1 (vcache_close) or peer closes: returns 0 within <= 250 ms. */
static int send_all_ex(int fd, const void *p, size_t n, const int *stopFlag, int maxWaitSec) {
  const char *c = p;
  double stallT0 = 0;
  while (n > 0) {
    if (stopFlag && __atomic_load_n(stopFlag, __ATOMIC_ACQUIRE)) return 0;
    ssize_t k = send(fd, c, n, MSG_NOSIGNAL);
    if (k <= 0) {
      if (k < 0 && errno == EINTR) continue;
      if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (stopFlag && __atomic_load_n(stopFlag, __ATOMIC_ACQUIRE)) return 0;
        if (sock_closed(fd)) return 0;
        if (maxWaitSec > 0) {
          double now = mono_s();
          if (stallT0 <= 0) stallT0 = now;
          else if (now - stallT0 >= (double)maxWaitSec) return 0;
        }
        continue;
      }
      return 0;
    }
    stallT0 = 0;
    c += k; n -= (size_t)k;
  }
  return 1;
}

static int send_all(int fd, const void *p, size_t n) {
  return send_all_ex(fd, p, n, NULL, 10);
}

static int pwrite_locked(VcSess *s, const unsigned char *p, size_t n, long long off) {
  pthread_rwlock_rdlock(&s->ioLock);
  int ok = pwrite_all_fd(s->fd, p, n, off);
  pthread_rwlock_unlock(&s->ioLock);
  return ok;
}

/* Race-free cached read under strict lock order ioLock(rd) -> mu.
   Returns bytes read (> 0 on disk hit), 0 on cache miss, or -1 on pread I/O error. */
static ssize_t read_cached_chunk(VcSess *s, long long pos, long long maxWant, unsigned char *buf,
                                 long long *availOut, long long *nextCOut) {
  pthread_rwlock_rdlock(&s->ioLock);
  pthread_mutex_lock(&s->mu);
  long long avail = rg_avail_at(s, pos);
  if (availOut) *availOut = avail;
  if (nextCOut) *nextCOut = avail > pos ? avail : rg_next_cached(s, pos);
  int fd = s->fd;
  pthread_mutex_unlock(&s->mu);

  ssize_t r = 0;
  if (avail > pos && fd >= 0) {
    long long want = avail - pos;
    if (want > maxWant) want = maxWant;
    if (want > VC_IO_BUF) want = VC_IO_BUF;
    do { r = pread(fd, buf, (size_t)want, (off_t)pos); } while (r < 0 && errno == EINTR);
    if (r <= 0) r = -1;
  }
  pthread_rwlock_unlock(&s->ioLock);
  return r;
}

static void build_hdrs(char *out, size_t cap, const char *baseHdrs, long long from, long long to) {
  int n = to >= from
    ? snprintf(out, cap, "Range: bytes=%lld-%lld", from, to)
    : snprintf(out, cap, "Range: bytes=%lld-", from);
  if (baseHdrs && baseHdrs[0] && n > 0 && (size_t)n + 2 < cap)
    snprintf(out + n, cap - (size_t)n, "\n%s", baseHdrs);
}

static int bad_media_ctype(const char *ct) {
  if (!ct || !ct[0]) return 0;
  return strcasestr(ct, "mpegurl") != NULL
      || strcasestr(ct, "text/html") != NULL
      || strcasestr(ct, "application/json") != NULL
      || strcasestr(ct, "dash+xml") != NULL
      || strcasestr(ct, "application/xml") != NULL
      || strcasestr(ct, "text/xml") != NULL;
}

static int parse_ll_strict(const char *p, const char **endOut, long long *valOut) {
  if (!p || *p < '0' || *p > '9') return 0;
  errno = 0;
  char *ep = NULL;
  long long v = strtoll(p, &ep, 10);
  if (errno == ERANGE || !ep || ep == p || v < 0) return 0;
  *valOut = v;
  if (endOut) *endOut = ep;
  return 1;
}

/* Strict RFC 7233 Content-Range parser (case-insensitive "bytes"). */
static int parse_content_range(const char *val, long long *aOut, long long *bOut, long long *totOut) {
  const char *p = val;
  while (*p == ' ' || *p == '\t') p++;
  if (strncasecmp(p, "bytes", 5) != 0) return 0;
  p += 5;
  if (*p != ' ' && *p != '\t') return 0;
  while (*p == ' ' || *p == '\t') p++;
  long long a = -1, b = -1, tot = -1;
  if (!parse_ll_strict(p, &p, &a) || *p != '-') return 0;
  p++;
  if (!parse_ll_strict(p, &p, &b) || b < a || *p != '/') return 0;
  p++;
  if (*p == '*') {
    tot = -1;
    p++;
  } else {
    if (!parse_ll_strict(p, &p, &tot) || tot <= b) return 0;
  }
  while (*p == ' ' || *p == '\t') p++;
  if (*p != 0 && *p != '\r' && *p != '\n') return 0;
  *aOut = a; *bOut = b; *totOut = tot;
  return 1;
}

static void cond_init_mono(pthread_cond_t *cv) {
#if defined(__linux__) || defined(__ANDROID__)
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(cv, &attr);
  pthread_condattr_destroy(&attr);
#else
  pthread_cond_init(cv, NULL);
#endif
}

static void cond_wait_ms(pthread_cond_t *cv, pthread_mutex_t *mu, int ms) {
  if (ms <= 0) return;
  struct timespec ts;
#if defined(__linux__) || defined(__ANDROID__)
  clock_gettime(CLOCK_MONOTONIC, &ts);
#else
  clock_gettime(CLOCK_REALTIME, &ts);
#endif
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (long)(ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_cond_timedwait(cv, mu, &ts);
}

/* ---- upstream probe concurrency & playhead-priority gate ---- */
static int probe_gate_enter(VcSess *s, int sock, long long pos, long long spanLen, int isMeta) {
  double deadline = mono_s() + 2.0;
  pthread_mutex_lock(&s->mu);
  for (;;) {
    if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || sock_closed(sock)) {
      pthread_mutex_unlock(&s->mu);
      return 0;
    }
    double now = mono_s();
    int starving = __atomic_load_n(&s->waiters, __ATOMIC_RELAXED) > 0 || s->prodErr > 0
                || s->backoffUntil > now || s->retryAfterUntil > now;
    if (!isMeta && starving) {
      pthread_mutex_unlock(&s->mu);
      return 0; /* yield immediately to starving foreground playback */
    }
    long long ahead = 0;
    if (s->complete) ahead = s->size;
    else {
      long long av = rg_avail_at(s, s->playPos);
      if (av > s->playPos) ahead = av - s->playPos;
    }
    int maxUp = isMeta ? (VC_MAX_UP_PROBES + 2)
              : (s->complete || ahead >= 8 * VC_MB) ? VC_MAX_UP_PROBES : 1;
    if (s->upProbes < maxUp) {
      s->upProbes++;
      pthread_mutex_unlock(&s->mu);
      (void)pos; (void)spanLen;
      return 1;
    }
    double rem = deadline - now;
    if (rem <= 0) {
      pthread_mutex_unlock(&s->mu);
      return 0;
    }
    int wms = (int)(rem * 1000.0);
    if (wms > 50) wms = 50;
    if (wms < 5) wms = 5;
    cond_wait_ms(&s->cv, &s->mu, wms);
  }
}

static void probe_gate_leave(VcSess *s) {
  pthread_mutex_lock(&s->mu);
  if (s->upProbes > 0) s->upProbes--;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

/* ---- single-producer stream worker (ONLY writer to s->fd and s->rg[]) ---- */
typedef struct {
  VcSess        *s;
  long long      reqFrom, reqTo;
  long long      curPos, flushMark;
  long long      maxBytes;          /* >= 0: hard byte cap for this stretch; < 0: unlimited */
  long long      writtenInStretch;
  unsigned       mySeekGen;
  int            mobileBounded;
  int            mobilePaused;      /* 1 if intentionally stopped by mobile-data gating */
  int            bgPaused;          /* 1 if intentionally suspended by app background */
  int            stalledWait;       /* 1 if aborted after 5 s zero-data while foreground playback waited */
  int            diskErr;           /* 1 if pwrite failed (ENOSPC/EIO) */
  int            retryAfterSec;     /* parsed Retry-After delta seconds on 429/503 */
  int            hopStatus, hopAcceptRanges, hopHasCR;
  long long      hopLen, hopTotal, hopStart, hopEnd;
  char           hopCtype[128];
  int            ready, failed;
  double         rateT0, lastDataAt, lastFlushAt;
  long long      rateBytes;
  long long      diskChkBytes;
  unsigned char *wbuf;
  size_t         wlen, wcap;
  long long      woff;
} ProdCtx;

static int prod_drain_buf(ProdCtx *u) {
  if (!u->wlen) return 1;
  if (!pwrite_locked(u->s, u->wbuf, u->wlen, u->woff)) {
    /* Roll curPos back to woff so unpersisted bytes are NEVER published into s->rg[] */
    u->curPos = u->woff;
    u->wlen = 0;
    u->diskErr = 1;
    u->failed = 1;
    return 0;
  }
  u->wlen = 0;
  return 1;
}

static void prod_flush(ProdCtx *u) {
  if (!prod_drain_buf(u)) {
    VcSess *s = u->s;
    pthread_mutex_lock(&s->mu);
    s->pausedDisk = 1;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
  }
  if (u->curPos <= u->flushMark) return;
  VcSess *s = u->s;
  int logPct = -1;
  double logCached = 0, logSize = 0, logRate = 0;

  pthread_mutex_lock(&s->mu);
  rg_add(s, u->flushMark, u->curPos);
  s->prodPos = u->curPos;
  if (s->wantPos >= 0 && rg_avail_at(s, s->wantPos) > s->wantPos) s->wantPos = -1;
  if (s->size > 0) {
    int pct = (int)((double)s->cachedBytes * 100.0 / (double)s->size);
    if (pct > 100) pct = 100;
    if (pct / 10 > s->lastPctLog / 10) {
      s->lastPctLog = pct;
      logPct = pct;
      logCached = (double)s->cachedBytes / VC_MB;
      logSize = (double)s->size / VC_MB;
      logRate = s->rateBps / 1e6;
    }
  }
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
  u->flushMark = u->curPos;
  u->lastFlushAt = mono_s();

  if (logPct >= 0) {
    fprintf(stderr, "[vcache] cached %d%% (%.0f / %.0f MB, %.1f MB/s)\n",
      logPct, logCached, logSize, logRate);
  }
}

static void prod_hdr(const char *line, void *ud) {
  ProdCtx *u = ud;
  int code = 0;
  if (!strncmp(line, "HTTP/", 5) && sscanf(line, "HTTP/%*s %d", &code) == 1) {
    u->hopStatus = code; u->hopAcceptRanges = 0; u->hopHasCR = 0;
    u->hopLen = -1; u->hopTotal = -1; u->hopStart = -1; u->hopEnd = -1;
    u->hopCtype[0] = 0; u->retryAfterSec = 0;
    u->ready = 0; u->failed = 0; /* reset on every new hop / retry */
    return;
  }
  if (!strncasecmp(line, "content-range:", 14)) {
    long long a = -1, b = -1, tot = -1;
    if (parse_content_range(line + 14, &a, &b, &tot)) {
      u->hopStart = a; u->hopEnd = b; u->hopTotal = tot; u->hopHasCR = 1;
    }
  } else if (!strncasecmp(line, "content-length:", 15)) {
    const char *v = line + 15;
    while (*v == ' ' || *v == '\t') v++;
    long long cl = -1;
    if (parse_ll_strict(v, NULL, &cl)) u->hopLen = cl;
  } else if (!strncasecmp(line, "accept-ranges:", 14)) {
    if (strcasestr(line + 14, "bytes")) u->hopAcceptRanges = 1;
  } else if (!strncasecmp(line, "retry-after:", 12)) {
    const char *v = line + 12;
    while (*v == ' ' || *v == '\t') v++;
    long long ra = -1;
    if (parse_ll_strict(v, NULL, &ra) && ra > 0) {
      if (ra > 8) ra = 8;
      u->retryAfterSec = (int)ra;
    }
  } else if (!strncasecmp(line, "content-type:", 13)) {
    const char *v = line + 13;
    while (*v == ' ' || *v == '\t') v++;
    snprintf(u->hopCtype, sizeof u->hopCtype, "%.*s", (int)strcspn(v, "\r\n"), v);
  } else if (line[0] == '\r' || line[0] == '\n') {
    if (u->hopStatus < 200 || (u->hopStatus >= 300 && u->hopStatus < 400)) return;
    if (u->hopStatus >= 400) {
      u->failed = 1;
      return;
    }
    if (bad_media_ctype(u->hopCtype)) {
      u->failed = 1;
      pthread_mutex_lock(&u->s->mu);
      if (!u->s->initDone) {
        u->s->initFail = 1; u->s->initDone = 1;
        pthread_cond_broadcast(&u->s->cv);
      }
      pthread_mutex_unlock(&u->s->mu);
      return;
    }
    if (u->hopStatus == 206) {
      if (!u->hopHasCR || u->hopStart != u->reqFrom) { u->failed = 1; return; }
    } else if (u->hopStatus == 200) {
      if (u->reqFrom > 0) { u->failed = 1; return; }
    } else {
      u->failed = 1;
      return;
    }

    long long totalSize = (u->hopStatus == 206 && u->hopTotal > 0) ? u->hopTotal
                        : (u->hopStatus == 200 && u->hopLen > 0) ? u->hopLen : 0;
    if (totalSize > VC_MAX_FILE_SIZE) totalSize = 0;

    VcSess *s = u->s;
    pthread_mutex_lock(&s->mu);
    if (!s->initDone) {
      if (u->hopStatus == 206 || u->hopAcceptRanges) s->rangeOk = 1;
      else if (s->rangeOk < 0) s->rangeOk = 0;
      if (u->hopCtype[0] && !s->ctype[0]) snprintf(s->ctype, sizeof s->ctype, "%s", u->hopCtype);
      /* Require server-confirmed Content-Length / Content-Range total (reject chunked unknown-length streams) */
      if (totalSize > 0) s->size = totalSize;
      else s->size = 0;
      /* Non-Range servers on metered mobile data or larger than budget cannot resume if capped:
         fail init fast so player.c falls back cleanly to direct linear streaming (no 8 MB / budget guillotine). */
      if (s->size <= 0 || (s->rangeOk == 0 && (vcache_metered() || s->size > s->budget))) {
        s->initFail = 1;
      } else if (!u->mobileBounded && s->size > s->budget && u->maxBytes > 0) {
        /* Sliding-window film: leave seek headroom on initial fill instead of saturating 100% of budget */
        long long initCap = calc_horizon(s, 0);
        if (initCap > 0 && initCap < u->maxBytes) u->maxBytes = initCap;
      }
      if (!s->initFail && s->size > 0 && s->prodEnd <= 0) s->prodEnd = s->size;
      s->initDone = 1;
      pthread_cond_broadcast(&s->cv);
    } else {
      if (u->hopStatus == 206 || u->hopAcceptRanges) s->rangeOk = 1;
      if (u->hopCtype[0] && !s->ctype[0]) snprintf(s->ctype, sizeof s->ctype, "%s", u->hopCtype);
    }
    int fail = s->initFail;
    pthread_mutex_unlock(&s->mu);
    if (fail) { u->failed = 1; return; }

    u->curPos = u->reqFrom;
    u->flushMark = u->reqFrom;
    u->wlen = 0;
    u->woff = u->reqFrom;
    u->lastDataAt = mono_s();
    u->lastFlushAt = u->lastDataAt;
    u->ready = 1;
  }
}

static int prod_body(const unsigned char *p, size_t n, void *ud) {
  ProdCtx *u = ud;
  VcSess *s = u->s;
  if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || u->failed) return 0;
  if (__atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE) != u->mySeekGen) {
    prod_flush(u);
    return 0;
  }
  if (vcache_mode() <= 0) {
    prod_flush(u);
    return 0;
  }

  int waiting = __atomic_load_n(&s->waiters, __ATOMIC_RELAXED);
  double now = mono_s();

  /* Suspend background prefetch cleanly while app is in non-PiP background */
  if (!waiting && __atomic_load_n(&gBgPaused, __ATOMIC_ACQUIRE)) {
    u->bgPaused = 1;
    prod_flush(u);
    return 0;
  }

  /* Progress heartbeat from libcurl (~1 Hz): flush pending bytes & recycle silent stalls promptly */
  if (!p || !n) {
    if (u->ready) {
      if (u->curPos > u->flushMark && (waiting > 0 || now - u->lastFlushAt >= 0.15)) prod_flush(u);
      if (waiting > 0 && u->lastDataAt > 0 && now - u->lastDataAt >= 5.0) {
        u->stalledWait = 1;
        prod_flush(u);
        return 0;
      }
    }
    return 1;
  }
  if (!u->ready) return 0;
  u->lastDataAt = now;

  /* Check if we switched onto metered mobile data mid-stream (guards BOTH ahead and wrap-around behind!) */
  if (!u->mobileBounded && vcache_metered()) {
    pthread_mutex_lock(&s->mu);
    int outside = u->curPos < s->playPos || u->curPos >= s->playPos + VC_MOBILE_MAX;
    if (outside) s->pausedMobile = 1;
    pthread_mutex_unlock(&s->mu);
    if (outside) { u->mobilePaused = 1; prod_flush(u); return 0; }
  }

  /* Respect hard stretch ceiling (budget room, requested range end, mobile step) */
  size_t take = n;
  int hitCap = 0;
  if (u->maxBytes >= 0 && u->writtenInStretch + (long long)take >= u->maxBytes) {
    long long rem = u->maxBytes - u->writtenInStretch;
    take = rem > 0 ? (size_t)rem : 0;
    hitCap = 1;
  }

  /* Periodic disk reserve check (outside mu, every 16 MB) */
  u->diskChkBytes += (long long)take;
  if (u->diskChkBytes >= 16 * VC_MB) {
    u->diskChkBytes = 0;
    char dir[1024];
    cache_dir(dir, sizeof dir);
    long long fr = free_mb_at(dir);
    long long res = vc_reserve_mb();
    if (fr >= 0 && fr < res) {
      prod_flush(u);
      pthread_mutex_lock(&s->mu);
      long long ap = s->playPos;
      int cp = s->canPunch;
      pthread_mutex_unlock(&s->mu);
      long long needB = (res - fr + 64) * VC_MB;
      if (!cp || evict_for_space(s, ap, needB, 1) <= 0 || free_mb_at(dir) < res) {
        fprintf(stderr, "[vcache] low disk (%lld MB free): pausing background cache\n", fr);
        pthread_mutex_lock(&s->mu);
        s->pausedDisk = 1;
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->mu);
        return 0;
      }
      clamp_budget_after_low_disk(s, dir);
    }
  }

  /* Batch small (<=16 KB mbedTLS) writes in 128 KB userspace buffer to cut pwrite/rwlock churn 8x */
  if (take > 0) {
    if (u->wbuf && take < u->wcap) {
      if (u->wlen + take > u->wcap) {
        if (!prod_drain_buf(u)) { prod_flush(u); return 0; }
      }
      if (u->wlen == 0) u->woff = u->curPos;
      memcpy(u->wbuf + u->wlen, p, take);
      u->wlen += take;
    } else {
      if (!prod_drain_buf(u)) { prod_flush(u); return 0; }
      if (!pwrite_locked(s, p, take, u->curPos)) {
        u->diskErr = 1; u->failed = 1;
        prod_flush(u);
        return 0;
      }
    }
    u->curPos += (long long)take;
    u->writtenInStretch += (long long)take;
    u->rateBytes += (long long)take;
  }

  if (now - u->rateT0 >= 1.0) {
    double bps = (double)u->rateBytes / (now - u->rateT0);
    pthread_mutex_lock(&s->mu);
    s->rateBps = s->rateBps > 0 ? s->rateBps * 0.6 + bps * 0.4 : bps;
    pthread_mutex_unlock(&s->mu);
    u->rateT0 = now;
    u->rateBytes = 0;
  }

  if (hitCap) {
    prod_flush(u);
    return 0;
  }

  long long unpub = u->curPos - u->flushMark;
  int shouldFlush = (waiting > 0 && (unpub >= VC_PUB_WAIT_B || now - u->lastFlushAt >= 0.03))
                 || (u->flushMark == u->reqFrom && unpub >= VC_PUB_FIRST_B)
                 || (unpub >= VC_PUB_BG_B)
                 || (now - u->lastFlushAt >= 0.15);
  if (shouldFlush) prod_flush(u);
  return 1;
}

static void *stream_worker(void *arg) {
  VcSess *s = arg;
  plat_thread_background(8);

  /* Probe hole-punch support off the main UI thread (cached once per process) */
  int canP = probe_punch(s->fd);
  pthread_mutex_lock(&s->mu);
  s->canPunch = canP;
  pthread_mutex_unlock(&s->mu);

  unsigned char *wbuf = malloc(VC_WBUF_B);
  NetPipe *pipe = net_pipe_new();
  if (!pipe) {
    free(wbuf);
    pthread_mutex_lock(&s->mu);
    s->initFail = 1; s->initDone = 1;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    sess_drop(s);
    return NULL;
  }

  int backoffMs = 400;
  int initTries = 0;
  double evictRetryAt = 0;
  long long evictLastPlay = -1;
  unsigned seenEvictReset = 0;

  while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    long long gs = 0, ge = -1, stretchMax = -1;
    int mobileBounded = 0, needEvict = 0, urgent = 0, evictAllowAhead = 0;
    long long evictWant = VC_EVICT_STEP, evictMin = vc_align_bytes();
    long long anchorPos = 0;
    unsigned myGen = 0;
    char url[4096], bhdr[512];
    int logComplete = 0;
    double logCompleteMb = 0;

    pthread_mutex_lock(&s->mu);
    for (;;) {
      if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || s->initFail || s->permDead) break;

      /* Reset timed eviction backoff if settings changed or playback cursor moved meaningfully */
      if (s->evictResetGen != seenEvictReset) { seenEvictReset = s->evictResetGen; evictRetryAt = 0; }
      if (evictRetryAt > 0 && evictLastPlay >= 0 && llabs(s->playPos - evictLastPlay) >= 8 * VC_MB) evictRetryAt = 0;
      int evictBlocked = evictRetryAt > 0 && mono_s() < evictRetryAt;

      int mobileBlk = vcache_metered();
      int modeOn = vcache_mode() > 0 && s->budget > 0;
      int bgSusp = __atomic_load_n(&gBgPaused, __ATOMIC_ACQUIRE) && __atomic_load_n(&s->waiters, __ATOMIC_RELAXED) == 0;

      /* Initial connect at t=0: discover size + redirect + start caching from byte 0 */
      if (!s->initDone) {
        gs = 0;
        ge = mobileBlk ? VC_MOBILE_STEP : -1;
        if (!modeOn) {
          stretchMax = 0;
        } else if (mobileBlk) {
          stretchMax = (s->budget < VC_MOBILE_STEP) ? s->budget : VC_MOBILE_STEP;
        } else {
          stretchMax = s->budget;
        }
        mobileBounded = mobileBlk;
        s->pausedMobile = 0;
        myGen = __atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE);
        break;
      }

      /* Non-PiP background pause: idle cleanly without hammering radio/Doze or tripping prodErr */
      if (bgSusp) {
        s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
        cond_wait_ms(&s->cv, &s->mu, 500);
        continue;
      }

      /* If user turned Video cache OFF mid-playback, let urgent misses route through passthrough */
      if (!modeOn) {
        s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1; s->pausedMobile = 0;
        if (s->wantPos >= 0) {
          s->pausedDisk = 1;
          s->wantPos = -1;
          pthread_cond_broadcast(&s->cv);
        }
        cond_wait_ms(&s->cv, &s->mu, 500);
        continue;
      }

      /* Proactive trim if user lowered budget mid-stream (e.g. full -> 2 GB), even when complete == 1 */
      if (s->cachedBytes > s->budget + 4 * VC_MB && s->canPunch && !evictBlocked) {
        long long excess = s->cachedBytes - s->budget;
        evictWant = excess > VC_EVICT_STEP ? VC_EVICT_STEP : excess;
        evictMin = vc_align_bytes();
        evictAllowAhead = 2;
        anchorPos = s->playPos;
        needEvict = 1;
        break;
      }

      if (s->complete) {
        s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1; s->pausedMobile = 0;
        cond_wait_ms(&s->cv, &s->mu, 1000);
        continue;
      }

      /* Priority 1: foreground playback waiting for uncached bytes at wantPos */
      urgent = 0;
      if (s->wantPos >= 0) {
        if (rg_avail_at(s, s->wantPos) > s->wantPos) {
          s->wantPos = -1;
          pthread_cond_broadcast(&s->cv);
        } else if (s->rangeOk == 1) {
          gs = s->wantPos;
          long long nc = rg_next_cached(s, gs);
          ge = (nc > gs) ? nc : s->size;
          urgent = 1;
        }
      }

      long long bgMinEvict = s->budget / 4;
      if (bgMinEvict > 16 * VC_MB) bgMinEvict = 16 * VC_MB;
      if (bgMinEvict < vc_align_bytes()) bgMinEvict = vc_align_bytes();

      /* Priority 2: continuous fill from playPos -> EOF (and wrap [0, playPos) ONLY when full film fits in budget) */
      if (!urgent) {
        if (s->rangeOk == 0) {
          long long avail0 = rg_avail_at(s, 0);
          if (avail0 >= s->size) { s->complete = 1; continue; }
          if (avail0 > 0) {
            /* Non-Range server interrupted mid-file: cannot resume; wake main waiters to exit/fallback */
            s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
            s->prodErr = VC_MAX_PROD_ERR;
            s->permDead = 1;
            pthread_cond_broadcast(&s->cv);
            break;
          }
          gs = 0; ge = s->size;
        } else {
          int fitsWhole = s->size <= s->budget;
          if (!rg_next_gap_ex(s, s->playPos, fitsWhole, &gs, &ge)) {
            if (fitsWhole) {
              s->complete = 1; s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1; s->pausedMobile = 0;
              logComplete = 1;
              logCompleteMb = (double)s->size / VC_MB;
              pthread_cond_broadcast(&s->cv);
              break;
            }
            s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1; s->pausedMobile = 0;
            cond_wait_ms(&s->cv, &s->mu, 500);
            continue;
          }
          if (!fitsWhole) {
            long long horizon = calc_horizon(s, s->playPos);
            /* Hysteresis prevents 500 ms micro-Range request storms once horizon is reached */
            long long minHorizonStep = s->budget / 8;
            if (minHorizonStep > 32 * VC_MB) minHorizonStep = 32 * VC_MB;
            if (minHorizonStep < bgMinEvict) minHorizonStep = bgMinEvict;
            long long spanToHorizon = horizon - gs;
            int closeToPlay = (gs - s->playPos) <= 32 * VC_MB;
            if (gs >= horizon || (horizon < s->size && spanToHorizon < minHorizonStep && !closeToPlay)) {
              s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1; s->pausedMobile = 0;
              cond_wait_ms(&s->cv, &s->mu, 500);
              continue;
            }
            if (ge > horizon) ge = horizon;
          }
        }
      }

      /* Mobile-data gating: keep healthy buffer ahead of playPos without caching entire film */
      if (mobileBlk) {
        long long ahead = gs - s->playPos;
        if (!urgent && (gs < s->playPos || ahead >= VC_MOBILE_LOW)) {
          s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
          s->pausedMobile = 1;
          cond_wait_ms(&s->cv, &s->mu, 500);
          continue;
        }
        if (ge > gs + VC_MOBILE_STEP) ge = gs + VC_MOBILE_STEP;
        mobileBounded = 1;
        s->pausedMobile = 0;
      } else {
        s->pausedMobile = 0;
      }

      /* Budget / eviction check: require batched room for background fill and >= 4 MB room for urgent seeks */
      long long room = s->budget - s->cachedBytes;
      long long urgMinRoom = s->budget / 4;
      if (urgMinRoom > 4 * VC_MB) urgMinRoom = 4 * VC_MB;
      if (urgMinRoom < 1) urgMinRoom = 1;
      long long needRoom = (s->size > s->budget && !mobileBlk)
        ? (urgent ? (evictBlocked ? 1 : urgMinRoom) : bgMinEvict)
        : 1;

      if (room < needRoom) {
        if (!s->canPunch) {
          s->pausedDisk = 1; s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
          pthread_cond_broadcast(&s->cv);
          cond_wait_ms(&s->cv, &s->mu, 1000);
          continue;
        }
        if (evictBlocked) {
          s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
          if (urgent) { s->pausedDisk = 1; pthread_cond_broadcast(&s->cv); }
          cond_wait_ms(&s->cv, &s->mu, 500);
          continue;
        }
        needEvict = 1;
        evictWant = VC_EVICT_STEP;
        evictMin = urgent ? vc_align_bytes() : bgMinEvict;
        evictAllowAhead = urgent ? 2 : 1; /* 1: only beyond active forward horizon; 2: reclaim aggressively */
        anchorPos = urgent ? gs : s->playPos;
        break;
      }

      /* Cap stretch on sliding-window films so eviction & disk checks run smoothly while keeping TCP alive */
      if (s->size > s->budget) {
        long long lim = room < VC_SLICE_B ? room : VC_SLICE_B;
        if (ge > gs + lim) ge = gs + lim;
      }
      stretchMax = room;
      if (ge > gs && (ge - gs) < stretchMax) stretchMax = ge - gs;
      myGen = __atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE);
      break;
    }

    if (logComplete) {
      pthread_mutex_unlock(&s->mu);
      fprintf(stderr, "[vcache] 100%% cached (%.0f MB)\n", logCompleteMb);
      continue;
    }

    if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || s->initFail || s->permDead) {
      s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
      pthread_mutex_unlock(&s->mu);
      break;
    }

    if (needEvict) {
      pthread_mutex_unlock(&s->mu);
      if (evict_unlocked(s, anchorPos, evictWant, evictMin, evictAllowAhead) <= 0) {
        evictRetryAt = mono_s() + 1.0;
        evictLastPlay = anchorPos;
        pthread_mutex_lock(&s->mu);
        s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1;
        if (urgent) s->pausedDisk = 1;
        pthread_cond_broadcast(&s->cv);
        cond_wait_ms(&s->cv, &s->mu, 500);
        pthread_mutex_unlock(&s->mu);
      } else {
        evictRetryAt = 0;
      }
      continue;
    }

    snprintf(url, sizeof url, "%s", s->url);
    snprintf(bhdr, sizeof bhdr, "%s", s->hdrs);
    int openEnd = (ge < 0) || (s->size > 0 && ge >= s->size);
    int wasInit = s->initDone;
    long long playSnap = s->playPos;
    int canPNow = s->canPunch;
    pthread_mutex_unlock(&s->mu);

    /* Check disk free space BEFORE marking prodActive (prevents flicker & multi-slice reclaims) */
    if (!urgent && wasInit) {
      char dir[1024];
      cache_dir(dir, sizeof dir);
      long long fr = free_mb_at(dir);
      long long res = vc_reserve_mb();
      if (fr >= 0 && fr < res) {
        long long needB = (res - fr + 64) * VC_MB;
        if (!canPNow || evict_for_space(s, playSnap, needB, 1) <= 0 || free_mb_at(dir) < res) {
          pthread_mutex_lock(&s->mu);
          s->prodActive = 0; s->prodPos = -1; s->prodEnd = -1; s->pausedDisk = 1;
          pthread_cond_broadcast(&s->cv);
          double diskUntil = mono_s() + 2.0;
          while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) && mono_s() < diskUntil
                 && __atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE) == myGen) {
            int rem = (int)((diskUntil - mono_s()) * 1000.0);
            if (rem <= 0) break;
            cond_wait_ms(&s->cv, &s->mu, rem > 250 ? 250 : rem);
          }
          pthread_mutex_unlock(&s->mu);
          continue;
        }
        clamp_budget_after_low_disk(s, dir);
      }
    }

    /* Re-validate under mu right before setting prodActive = 1 (eliminates seek-vs-prodActive=0 livelock!) */
    pthread_mutex_lock(&s->mu);
    if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || s->initFail || s->permDead) {
      pthread_mutex_unlock(&s->mu);
      break;
    }
    if (wasInit && (__atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE) != myGen
                    || (!urgent && s->wantPos >= 0)
                    || vcache_mode() <= 0 || s->budget <= 0
                    || (__atomic_load_n(&gBgPaused, __ATOMIC_ACQUIRE) && __atomic_load_n(&s->waiters, __ATOMIC_RELAXED) == 0))) {
      pthread_mutex_unlock(&s->mu);
      continue;
    }
    int forceFresh = s->netFresh;
    s->netFresh = 0;
    s->prodPos = gs;
    s->prodEnd = openEnd ? (s->size > 0 ? s->size : VC_MAX_FILE_SIZE) : ge;
    s->prodGen = myGen;
    s->prodActive = 1;
    s->pausedDisk = 0;
    pthread_mutex_unlock(&s->mu);

    if (forceFresh) net_pipe_fresh(pipe);

    char hdr[700];
    build_hdrs(hdr, sizeof hdr, bhdr, gs, openEnd ? -1 : ge - 1);

    ProdCtx u;
    memset(&u, 0, sizeof u);
    u.s = s;
    u.reqFrom = gs;
    u.reqTo = openEnd ? -1 : ge - 1;
    u.curPos = gs;
    u.flushMark = gs;
    u.maxBytes = stretchMax;
    u.mySeekGen = myGen;
    u.mobileBounded = mobileBounded;
    u.rateT0 = mono_s();
    u.lastDataAt = u.rateT0;
    u.lastFlushAt = u.rateT0;
    u.wbuf = wbuf;
    u.wcap = wbuf ? VC_WBUF_B : 0;
    u.woff = gs;

    int stallSec = wasInit ? 10 : 15;
    long connMs = wasInit ? 6000 : 10000;
    int st = net_pipe_run(pipe, url, hdr, 0, prod_hdr, prod_body, &u, stallSec, connMs);
    prod_flush(&u);

    int logInitFail = 0, logHttp = 0, permDeadNow = 0;
    pthread_mutex_lock(&s->mu);
    s->prodActive = 0;
    s->prodPos = -1;
    s->prodEnd = -1;
    int pivoted = __atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE) != myGen
               || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE);

    if (!s->initDone) {
      initTries++;
      int code = u.hopStatus > 0 ? u.hopStatus : (st > 0 ? st : 0);
      if (code >= 400 && code < 500 && code != 429) initTries = 2;
      if (initTries >= 2) {
        s->initFail = 1; s->initDone = 1; s->initHttpStatus = code;
        logInitFail = 1; logHttp = code;
      }
      pthread_cond_broadcast(&s->cv);
      if (!s->initDone && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) cond_wait_ms(&s->cv, &s->mu, 300);
      pthread_mutex_unlock(&s->mu);
      if (logInitFail)
        fprintf(stderr, "[vcache] upstream init failed (HTTP %d): falling back to direct stream\n", logHttp);
      continue;
    }

    if (s->initFail) {
      pthread_cond_broadcast(&s->cv);
      pthread_mutex_unlock(&s->mu);
      break;
    }

    int needBackoff = 0;
    int hcode = u.hopStatus;
    if (pivoted || u.mobilePaused || u.bgPaused || u.diskErr || s->pausedDisk || u.curPos > gs) {
      s->prodErr = 0;
      s->backoffUntil = 0;
      backoffMs = 400;
      if (u.stalledWait) net_pipe_fresh(pipe);
    } else if (u.stalledWait) {
      /* Foreground reader starved for 5 s: force immediate fresh TCP/TLS reconnect once before backing off */
      s->prodErr++;
      net_pipe_fresh(pipe);
      if (s->prodErr >= 2) needBackoff = 1;
    } else if (hcode == 401 || hcode == 403 || hcode == 404 || hcode == 410) {
      s->prodErr = VC_MAX_PROD_ERR;
      s->permDead = 1;
      permDeadNow = 1;
    } else {
      s->prodErr++;
      needBackoff = 1;
      net_pipe_fresh(pipe);
    }

    if (permDeadNow) {
      pthread_cond_broadcast(&s->cv);
      pthread_mutex_unlock(&s->mu);
      fprintf(stderr, "[vcache] upstream permanently refused (HTTP %d): stopping background cache\n", hcode);
      break;
    }

    /* Enforce real deadline-based exponential backoff without letting client_thread wake us in < 1 ms! */
    if (needBackoff && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
      int delayMs = backoffMs;
      double nowB = mono_s();
      if (u.retryAfterSec > 0) {
        int raMs = u.retryAfterSec * 1000;
        if (raMs > 8000) raMs = 8000;
        if (raMs > delayMs) delayMs = raMs;
        s->retryAfterUntil = nowB + (double)raMs / 1000.0;
      }
      if (delayMs > 8000) delayMs = 8000;
      s->backoffUntil = nowB + (double)delayMs / 1000.0;
      if (s->prodErr >= VC_MAX_PROD_ERR) pthread_cond_broadcast(&s->cv);
      while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) && !s->netFresh) {
        double tNow = mono_s();
        double hardUntil = s->retryAfterUntil;
        double softUntil = (__atomic_load_n(&s->seekGen, __ATOMIC_ACQUIRE) == myGen) ? s->backoffUntil : 0;
        double until = hardUntil > softUntil ? hardUntil : softUntil;
        if (until <= tNow) break;
        int rem = (int)((until - tNow) * 1000.0);
        if (rem <= 0) break;
        cond_wait_ms(&s->cv, &s->mu, rem > 250 ? 250 : rem);
      }
      s->backoffUntil = 0;
      if (mono_s() >= s->retryAfterUntil) s->retryAfterUntil = 0;
      if (backoffMs < 4000) backoffMs *= 2;
    } else {
      pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->mu);
  }

  free(wbuf);
  net_pipe_free(pipe);
  sess_drop(s);
  return NULL;
}

/* ---- read-only probe / passthrough upstream fetch (never writes disk or interrupts stream_worker) ---- */
typedef struct {
  VcSess     *s;
  int         sock;
  long long   curPos;
  long long   reqFrom, reqTo;
  const char *pendHdr;
  size_t      pendHdrLen;
  int        *hdrSent;         /* shared across segments so HTTP 206 commits only after valid data/headers */
  int         maxWaitSec;      /* 0 = indefinite during paused playback; 15 = bounded probes */
  int         sockErr;         /* 1 if local client socket closed / stopped */
  int         hopStatus, hopHasCR;
  long long   hopStart, hopEnd;
  char        hopCtype[128];
  int         ready, failed;
} ProbeCtx;

static void probe_hdr(const char *line, void *ud) {
  ProbeCtx *u = ud;
  int code = 0;
  if (!strncmp(line, "HTTP/", 5) && sscanf(line, "HTTP/%*s %d", &code) == 1) {
    u->hopStatus = code; u->hopHasCR = 0;
    u->hopStart = -1; u->hopEnd = -1; u->hopCtype[0] = 0;
    u->ready = 0; u->failed = 0;
    return;
  }
  if (!strncasecmp(line, "content-range:", 14)) {
    long long a = -1, b = -1, tot = -1;
    if (parse_content_range(line + 14, &a, &b, &tot)) {
      u->hopStart = a; u->hopEnd = b; u->hopHasCR = 1;
    }
  } else if (!strncasecmp(line, "content-type:", 13)) {
    const char *v = line + 13;
    while (*v == ' ' || *v == '\t') v++;
    snprintf(u->hopCtype, sizeof u->hopCtype, "%.*s", (int)strcspn(v, "\r\n"), v);
  } else if (line[0] == '\r' || line[0] == '\n') {
    if (u->hopStatus < 200 || (u->hopStatus >= 300 && u->hopStatus < 400)) return;
    if (u->hopStatus >= 400 || bad_media_ctype(u->hopCtype)) {
      u->failed = 1;
      return;
    }
    int ok206 = (u->hopStatus == 206 && u->hopHasCR && u->hopStart == u->reqFrom);
    int ok200 = (u->hopStatus == 200 && u->reqFrom == 0);
    if (!ok206 && !ok200) {
      u->failed = 1;
      return;
    }
    if (u->hdrSent && !*u->hdrSent && u->pendHdr && u->pendHdrLen > 0) {
      if (!send_all_ex(u->sock, u->pendHdr, u->pendHdrLen, &u->s->stop, 10)) {
        u->sockErr = 1;
        u->failed = 1;
        return;
      }
      *u->hdrSent = 1;
    }
    u->ready = 1;
  }
}

static int probe_body(const unsigned char *p, size_t n, void *ud) {
  ProbeCtx *u = ud;
  VcSess *s = u->s;
  if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || u->failed) return 0;
  if (!p || !n) {
    if (sock_closed(u->sock)) { u->sockErr = 1; return 0; }
    return 1;
  }
  if (!u->ready) return 0;

  long long remain = u->reqTo - u->curPos + 1;
  if (remain <= 0) return 0;
  size_t take = (long long)n > remain ? (size_t)remain : n;

  if (!send_all_ex(u->sock, p, take, &s->stop, u->maxWaitSec)) {
    u->sockErr = 1;
    u->failed = 1;
    return 0;
  }
  u->curPos += (long long)take;
  return u->hopStatus == 206 ? 1 : (u->curPos <= u->reqTo);
}

/* Serve exact byte span [spanA, spanB] to client socket c using race-free disk hits + gated kept-alive probe NetPipe.
   Read-only wrt disk cache (never fragments s->rg[] or races eviction). */
static int serve_probe_span(VcSess *s, int c, NetPipe **npInOut, const char *url, const char *bhdr,
                            long long spanA, long long spanB, unsigned char *buf,
                            const char *pendHdr, size_t pendHdrLen, int *hdrSent, int *upStatusOut,
                            int maxWaitSec, int bypassGate) {
  if (upStatusOut) *upStatusOut = 0;
  long long pos = spanA;
  long long fsz = 0;
  pthread_mutex_lock(&s->mu);
  fsz = s->size;
  pthread_mutex_unlock(&s->mu);

  while (pos <= spanB && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    long long avail = -1, nextC = -1;
    ssize_t r = read_cached_chunk(s, pos, spanB - pos + 1, buf, &avail, &nextC);
    if (r > 0) {
      if (hdrSent && !*hdrSent && pendHdr && pendHdrLen > 0) {
        if (!send_all_ex(c, pendHdr, pendHdrLen, &s->stop, 10)) return 0;
        *hdrSent = 1;
      }
      if (!send_all_ex(c, buf, (size_t)r, &s->stop, maxWaitSec)) return 0;
      pos += r;
      continue;
    }
    if (r < 0) return 0;

    /* Avoid t=0 startup stampede (net_size, mkv_open, subs_os_hash): if stream_worker is actively
       streaming right behind pos (<= 256 KB away), bump waiters so stream_worker flushes at 16 KB promptly */
    int waitedHit = 0;
    pthread_mutex_lock(&s->mu);
    if (s->prodActive && s->prodPos >= 0 && pos >= s->prodPos && (pos - s->prodPos) <= 256 * 1024) {
      __atomic_add_fetch(&s->waiters, 1, __ATOMIC_RELAXED);
      double deadline = mono_s() + 0.4;
      while (rg_avail_at(s, pos) <= pos && s->prodActive && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        if (mono_s() >= deadline || sock_closed(c)) break;
        cond_wait_ms(&s->cv, &s->mu, 30);
      }
      __atomic_sub_fetch(&s->waiters, 1, __ATOMIC_RELAXED);
      if (rg_avail_at(s, pos) > pos) waitedHit = 1;
    }
    int rangeOk = s->rangeOk;
    pthread_mutex_unlock(&s->mu);
    if (waitedHit) continue;
    if (sock_closed(c)) return 0;
    if (rangeOk == 0 && pos > 0) {
      if (upStatusOut) *upStatusOut = 501;
      return 0;
    }

    int isMeta = bypassGate || pos < VC_KEEP_END || (fsz > 0 && pos >= fsz - VC_KEEP_END) || (spanB - spanA + 1) <= 4096;
    if (!bypassGate && !probe_gate_enter(s, c, pos, spanB - pos + 1, isMeta)) {
      if (upStatusOut) *upStatusOut = 503;
      return 0;
    }

    long long fetchEnd = spanB;
    if (nextC > pos && nextC - 1 < fetchEnd) fetchEnd = nextC - 1;
    if (!*npInOut) *npInOut = probe_take(s);
    if (!*npInOut) {
      if (!bypassGate) probe_gate_leave(s);
      return 0;
    }

    char hdr[700];
    build_hdrs(hdr, sizeof hdr, bhdr, pos, fetchEnd);
    ProbeCtx u;
    memset(&u, 0, sizeof u);
    u.s = s; u.sock = c;
    u.reqFrom = pos; u.reqTo = fetchEnd;
    u.curPos = pos;
    u.pendHdr = pendHdr; u.pendHdrLen = pendHdrLen; u.hdrSent = hdrSent;
    u.maxWaitSec = maxWaitSec;

    net_pipe_run(*npInOut, url, hdr, 0, probe_hdr, probe_body, &u, 15, 8000);
    if (!bypassGate) probe_gate_leave(s);
    if (u.hopStatus > 0 && upStatusOut) *upStatusOut = u.hopStatus;
    if (u.failed || u.curPos <= pos) return 0;
    pos = u.curPos;
  }
  return pos > spanB;
}

/* ---- transparent 1-RTT upstream multipart/byteranges passthrough ---- */
typedef struct {
  VcSess   *s;
  int       sock;
  int       reqKeep;
  int       keepOut;
  int       hdrSent;
  int       hopStatus;
  long long hopLen;
  long long sentBytes;
  char      hopCtype[192];
  int       ready, failed, notMulti;
} MpCtx;

static void mp_hdr(const char *line, void *ud) {
  MpCtx *u = ud;
  int code = 0;
  if (!strncmp(line, "HTTP/", 5) && sscanf(line, "HTTP/%*s %d", &code) == 1) {
    u->hopStatus = code; u->hopLen = -1; u->hopCtype[0] = 0;
    u->ready = 0; u->failed = 0; u->notMulti = 0;
    return;
  }
  if (!strncasecmp(line, "content-type:", 13)) {
    const char *v = line + 13;
    while (*v == ' ' || *v == '\t') v++;
    snprintf(u->hopCtype, sizeof u->hopCtype, "%.*s", (int)strcspn(v, "\r\n"), v);
  } else if (!strncasecmp(line, "content-length:", 15)) {
    const char *v = line + 15;
    while (*v == ' ' || *v == '\t') v++;
    long long cl = -1;
    if (parse_ll_strict(v, NULL, &cl)) u->hopLen = cl;
  } else if (line[0] == '\r' || line[0] == '\n') {
    if (u->hopStatus < 200 || (u->hopStatus >= 300 && u->hopStatus < 400)) return;
    if (u->hopStatus >= 400) { u->failed = 1; return; }
    if (u->hopStatus != 206 || !strcasestr(u->hopCtype, "multipart/byteranges") || !strcasestr(u->hopCtype, "boundary=")) {
      u->notMulti = 1; u->failed = 1;
      return;
    }
    char h[512];
    int hl;
    if (u->hopLen >= 0) {
      u->keepOut = u->reqKeep;
      hl = snprintf(h, sizeof h,
        "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\nContent-Length: %lld\r\nConnection: %s\r\n\r\n",
        u->hopCtype, u->hopLen, u->keepOut ? "keep-alive" : "close");
    } else {
      u->keepOut = 0;
      hl = snprintf(h, sizeof h,
        "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\nConnection: close\r\n\r\n", u->hopCtype);
    }
    if (hl <= 0 || (size_t)hl >= sizeof h || !send_all_ex(u->sock, h, (size_t)hl, &u->s->stop, 10)) {
      u->failed = 1;
      return;
    }
    u->hdrSent = 1;
    u->ready = 1;
  }
}

static int mp_body(const unsigned char *p, size_t n, void *ud) {
  MpCtx *u = ud;
  if (__atomic_load_n(&u->s->stop, __ATOMIC_ACQUIRE) || u->failed) return 0;
  if (!p || !n) return sock_closed(u->sock) ? 0 : 1;
  if (!u->ready) return 0;
  if (u->hopLen >= 0 && u->sentBytes + (long long)n > u->hopLen) {
    u->failed = 1;
    return 0;
  }
  if (!send_all_ex(u->sock, p, n, &u->s->stop, 15)) { u->failed = 1; return 0; }
  u->sentBytes += (long long)n;
  return 1;
}

/* ---- strict HTTP/1.1 & RFC 7233 parsers ---- */
typedef struct {
  long long a, b;
  int suffix;
  int openEnd;
} RawRange;

/* Returns: >0 number of valid parsed range specs, 0 if no Range header or syntactically invalid (ignore per RFC 7233),
   -1 if Range header has >maxParts specs (rejected cleanly rather than silently downgrading a probe to 200 OK). */
static int parse_ranges(const char *req, RawRange *out, int maxParts) {
  const char *p = req;
  const char *rg = NULL;
  while ((p = strchr(p, '\n')) != NULL) {
    p++;
    if (!strncasecmp(p, "range:", 6)) { rg = p + 6; break; }
  }
  if (!rg) return 0;
  const char *lineEnd = strpbrk(rg, "\r\n");
  if (!lineEnd) lineEnd = rg + strlen(rg);
  while (rg < lineEnd && (*rg == ' ' || *rg == '\t')) rg++;
  if (lineEnd - rg < 6 || strncasecmp(rg, "bytes=", 6) != 0) return 0;
  const char *b = rg + 6;

  int n = 0;
  while (b < lineEnd) {
    while (b < lineEnd && (*b == ' ' || *b == '\t')) b++;
    if (b >= lineEnd) return 0;
    if (n >= maxParts) return -1;

    if (*b == '-') {
      const char *ep = NULL;
      long long suf = -1;
      if (!parse_ll_strict(b + 1, &ep, &suf)) return 0;
      b = ep;
      while (b < lineEnd && (*b == ' ' || *b == '\t')) b++;
      if (b < lineEnd && *b != ',') return 0;
      out[n++] = (RawRange){ suf, -1, 1, 0 };
    } else if (*b >= '0' && *b <= '9') {
      const char *ep = NULL;
      long long from = -1;
      if (!parse_ll_strict(b, &ep, &from) || ep >= lineEnd || *ep != '-') return 0;
      b = ep + 1;
      long long to = -1;
      int openEnd = 1;
      if (b < lineEnd && *b >= '0' && *b <= '9') {
        if (!parse_ll_strict(b, &ep, &to) || to < from) return 0;
        b = ep;
        openEnd = 0;
      }
      while (b < lineEnd && (*b == ' ' || *b == '\t')) b++;
      if (b < lineEnd && *b != ',') return 0;
      out[n++] = (RawRange){ from, to, 0, openEnd };
    } else {
      return 0;
    }

    if (b < lineEnd) {
      if (*b != ',') return 0;
      b++;
    }
  }
  return n;
}

static int resolve_ranges(const RawRange *raw, int nRaw, long long size, VcRg *out) {
  int n = 0;
  for (int i = 0; i < nRaw; i++) {
    long long a, b;
    if (raw[i].suffix) {
      long long suf = raw[i].a;
      if (suf <= 0) continue; /* bytes=-0 is unsatisfiable -> 416 */
      a = size > suf ? size - suf : 0;
      b = size - 1;
    } else {
      a = raw[i].a;
      b = (!raw[i].openEnd && raw[i].b >= 0 && raw[i].b < size) ? raw[i].b : size - 1;
    }
    if (a < 0 || a >= size || b < a) continue;
    out[n++] = (VcRg){ a, b };
  }
  return n;
}

/* Sort and coalesce overlapping or close (<= mergeGap) multipart ranges without signed overflow. */
static int coalesce_parts(VcRg *parts, int n, long long mergeGap) {
  if (n <= 1) return n;
  if (mergeGap < 0) mergeGap = 0;
  for (int i = 1; i < n; i++) {
    VcRg cur = parts[i];
    int j = i - 1;
    while (j >= 0 && parts[j].a > cur.a) { parts[j + 1] = parts[j]; j--; }
    parts[j + 1] = cur;
  }
  int m = 0;
  for (int i = 0; i < n; i++) {
    if (m > 0 && (parts[i].a <= parts[m - 1].b || (parts[i].a - parts[m - 1].b - 1) <= mergeGap)) {
      if (parts[i].b > parts[m - 1].b) parts[m - 1].b = parts[i].b;
    } else {
      parts[m++] = parts[i];
    }
  }
  return m;
}

static int header_connection_close(const char *req) {
  const char *p = req;
  while ((p = strchr(p, '\n')) != NULL) {
    p++;
    if (strncasecmp(p, "connection:", 11) != 0) continue;
    const char *v = p + 11;
    const char *end = strpbrk(v, "\r\n");
    if (!end) end = v + strlen(v);
    while (v < end) {
      while (v < end && (*v == ' ' || *v == '\t' || *v == ',')) v++;
      const char *t = v;
      while (v < end && *v != ',' && *v != ' ' && *v != '\t') v++;
      if (v - t == 5 && !strncasecmp(t, "close", 5)) return 1;
    }
  }
  return 0;
}

/* Strict HTTP request-line parser: "<METHOD> /v/<id>[/<rest>] HTTP/1.<0|1>" */
static int parse_req_line(const char *req, char *methOut, size_t methCap, unsigned *idOut, int *isHttp11Out) {
  const char *le = strstr(req, "\r\n");
  if (!le) return 0;
  const char *sp1 = memchr(req, ' ', (size_t)(le - req));
  if (!sp1 || sp1 == req || (size_t)(sp1 - req) >= methCap) return 0;
  memcpy(methOut, req, (size_t)(sp1 - req));
  methOut[sp1 - req] = 0;

  const char *path = sp1 + 1;
  const char *sp2 = memchr(path, ' ', (size_t)(le - path));
  if (!sp2 || sp2 == path) return 0;

  const char *ver = sp2 + 1;
  size_t verLen = (size_t)(le - ver);
  if (verLen == 8 && !memcmp(ver, "HTTP/1.1", 8)) *isHttp11Out = 1;
  else if (verLen == 8 && !memcmp(ver, "HTTP/1.0", 8)) *isHttp11Out = 0;
  else return 0;

  if ((size_t)(sp2 - path) < 4 || memcmp(path, "/v/", 3) != 0) return -1;
  const char *idStart = path + 3;
  if (idStart >= sp2 || *idStart < '0' || *idStart > '9') return -1;
  errno = 0;
  char *ep = NULL;
  unsigned long id = strtoul(idStart, &ep, 10);
  if (errno == ERANGE || !ep || ep == idStart || id == 0 || id > UINT_MAX) return -1;
  if (ep != sp2 && *ep != '/') return -1;
  *idOut = (unsigned)id;
  return 1;
}

static void send_http_err(int c, int code) {
  const char *msg = code == 400 ? "400 Bad Request"
                  : code == 403 ? "403 Forbidden"
                  : code == 404 ? "404 Not Found"
                  : code == 405 ? "405 Method Not Allowed"
                  : code == 429 ? "429 Too Many Requests"
                  : code == 431 ? "431 Request Header Fields Too Large"
                  : code == 501 ? "501 Not Implemented"
                  : code == 503 ? "503 Service Unavailable"
                  : "502 Bad Gateway";
  char h[192];
  int hl = snprintf(h, sizeof h, "HTTP/1.1 %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", msg);
  if (hl > 0 && (size_t)hl < sizeof h) send_all(c, h, (size_t)hl);
}

/* ---- local HTTP loopback client handler (runs at normal foreground priority for low-latency seek delivery) ---- */
static void *client_thread(void *arg) {
  int c = (int)(intptr_t)arg;
  {
    struct timeval rtv = { 10, 0 }, stv = { 0, 250000 }; /* 250 ms send timeout -> prompt close on vcache_close() */
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof rtv);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof stv);
    int one = 1, snd = 262144;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(c, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
#ifdef SO_NOSIGPIPE
    setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  }

  unsigned char *buf = malloc(VC_IO_BUF);
  if (!buf) {
    close(c);
    __atomic_sub_fetch(&gClients, 1, __ATOMIC_RELAXED);
    return NULL;
  }

  for (;;) {
    /* Read full HTTP request headers (multipart Range lists from seekprev can be >1 KB) */
    char req[4096];
    size_t got = 0;
    const char *hdrEnd = NULL;
    int badNull = 0;
    while (got < sizeof req - 1) {
      ssize_t k = recv(c, req + got, sizeof req - 1 - got, 0);
      if (k <= 0) {
        if (k < 0 && errno == EINTR) continue;
        break;
      }
      if (memchr(req + got, '\0', (size_t)k) != NULL) { badNull = 1; break; }
      got += (size_t)k;
      hdrEnd = memmem(req, got, "\r\n\r\n", 4);
      if (hdrEnd) break;
    }
    if (badNull) { send_http_err(c, 400); break; }
    if (!hdrEnd) {
      if (got >= sizeof req - 1) send_http_err(c, 431);
      break;
    }

    size_t hdrLen = (size_t)(hdrEnd - req);
    int pipelined = (hdrLen + 4 < got);
    req[hdrLen + 2] = 0;

    char meth[16] = "";
    unsigned id = 0;
    int isHttp11 = 0;
    int pr = parse_req_line(req, meth, sizeof meth, &id, &isHttp11);
    if (pr == 0) { send_http_err(c, 400); break; }

    int isHead = !strcmp(meth, "HEAD");
    if (!isHead && strcmp(meth, "GET") != 0) { send_http_err(c, 405); break; }
    if (pr < 0) { send_http_err(c, 404); break; }

    int reqKeep = !pipelined && isHttp11 && !header_connection_close(req);

    VcSess *s = sess_by_id(id);
    if (!s) { send_http_err(c, 404); break; }

    /* Single-flight wait for initial size/content-type discovery by stream_worker */
    pthread_mutex_lock(&s->mu);
    while (!s->initDone && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
      cond_wait_ms(&s->cv, &s->mu, 100);
      if (sock_closed(c)) { pthread_mutex_unlock(&s->mu); sess_drop(s); goto done; }
    }
    int initFail = s->initFail || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) || s->size <= 0;
    int initHttp = s->initHttpStatus;
    int rangeOk = s->rangeOk;
    int multiOk = s->multiOk;
    long long size = s->size;
    long long playPosSnap = s->playPos;
    char url[4096], bhdr[512], ctype[128];
    snprintf(url, sizeof url, "%s", s->url);
    snprintf(bhdr, sizeof bhdr, "%s", s->hdrs);
    snprintf(ctype, sizeof ctype, "%s", s->ctype[0] ? s->ctype : "application/octet-stream");
    pthread_mutex_unlock(&s->mu);

    if (initFail) {
      int st = (initHttp == 403 || initHttp == 404 || initHttp == 429 || initHttp == 503) ? initHttp : 502;
      send_http_err(c, st);
      sess_drop(s);
      break;
    }

    const char *acceptRanges = rangeOk == 0 ? "none" : "bytes";

    /* HEAD: instant local response (keep-alive friendly) */
    if (isHead) {
      char h[512];
      int hl = snprintf(h, sizeof h,
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nAccept-Ranges: %s\r\n"
        "Content-Length: %lld\r\nConnection: %s\r\n\r\n",
        ctype, acceptRanges, size, reqKeep ? "keep-alive" : "close");
      int ok = hl > 0 && (size_t)hl < sizeof h && send_all_ex(c, h, (size_t)hl, &s->stop, 10);
      sess_drop(s);
      if (ok && reqKeep) continue;
      break;
    }

    RawRange rawRg[VC_MAX_PARTS];
    int nRaw = parse_ranges(req, rawRg, VC_MAX_PARTS);
    if (nRaw < 0) {
      send_http_err(c, 400);
      sess_drop(s);
      break;
    }
    VcRg parts[VC_MAX_PARTS];
    int nParts = nRaw > 0 ? resolve_ranges(rawRg, nRaw, size, parts) : 0;

    if (nRaw > 0 && nParts == 0) {
      char h[256];
      int hl = snprintf(h, sizeof h,
        "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lld\r\n"
        "Content-Length: 0\r\nConnection: %s\r\n\r\n", size, reqKeep ? "keep-alive" : "close");
      int ok = hl > 0 && (size_t)hl < sizeof h && send_all_ex(c, h, (size_t)hl, &s->stop, 10);
      sess_drop(s);
      if (ok && reqKeep) continue;
      break;
    }

    /* Multipart range response (RFC 7233 — accelerates seekprev batches from cache or gated 1-RTT passthrough) */
    if (nRaw >= 2 && nParts >= 1) {
      nParts = coalesce_parts(parts, nParts, VC_MP_MERGE_GAP);

      long long spanSum = 0;
      int spanBad = 0;
      for (int i = 0; i < nParts; i++) {
        long long plen = parts[i].b - parts[i].a + 1;
        if (plen <= 0 || plen > VC_PROBE_MAX_B || spanSum > VC_PROBE_MAX_B - plen) { spanBad = 1; break; }
        spanSum += plen;
      }
      if (spanBad) {
        send_http_err(c, 400);
        sess_drop(s);
        break;
      }

      int nUncached = 0;
      pthread_mutex_lock(&s->mu);
      for (int i = 0; i < nParts; i++) {
        long long av = rg_avail_at(s, parts[i].a);
        if (av <= parts[i].b) nUncached++;
      }
      multiOk = s->multiOk;
      pthread_mutex_unlock(&s->mu);

      if (nUncached > 0 && rangeOk == 0) {
        send_http_err(c, 501);
        sess_drop(s);
        break;
      }

      /* If upstream already proved multipart-incapable, return 501 when uncached so seekprev stays on single-range */
      if (nUncached > 0 && multiOk == 0) {
        send_http_err(c, 501);
        sess_drop(s);
        break;
      }

      /* Forward 1-RTT upstream multipart when >4 parts uncached OR on first uncached probe (multiOk == -1) */
      if (nUncached > 0 && (nUncached > 4 || multiOk < 0) && rangeOk == 1) {
        if (!probe_gate_enter(s, c, parts[0].a, spanSum, 0)) {
          send_http_err(c, 503);
          sess_drop(s);
          break;
        }
        char mrg[1600];
        int mo = snprintf(mrg, sizeof mrg, "Range: bytes=");
        int rgOk = mo > 0 && (size_t)mo < sizeof mrg;
        for (int i = 0; i < nParts && rgOk; i++) {
          int w = snprintf(mrg + mo, sizeof mrg - (size_t)mo, "%s%lld-%lld", i ? "," : "", parts[i].a, parts[i].b);
          if (w <= 0 || (size_t)(mo + w) >= sizeof mrg) rgOk = 0;
          else mo += w;
        }
        if (rgOk && bhdr[0]) {
          int w = snprintf(mrg + mo, sizeof mrg - (size_t)mo, "\n%s", bhdr);
          if (w <= 0 || (size_t)(mo + w) >= sizeof mrg) rgOk = 0;
        }
        if (rgOk) {
          NetPipe *np = probe_take(s);
          MpCtx mu;
          memset(&mu, 0, sizeof mu);
          mu.s = s; mu.sock = c; mu.reqKeep = reqKeep;
          int mrc = np ? net_pipe_run(np, url, mrg, 0, mp_hdr, mp_body, &mu, 12, 8000) : 0;
          probe_put(s, np);
          probe_gate_leave(s);
          if (!mu.hdrSent) {
            if (mu.notMulti || (multiOk < 0 && mrc == 0 && mu.hopStatus == 0)) {
              pthread_mutex_lock(&s->mu);
              s->multiOk = 0;
              pthread_mutex_unlock(&s->mu);
              send_http_err(c, 501);
            } else if (mu.hopStatus == 429 || mu.hopStatus == 503 || mu.hopStatus == 403 || mu.hopStatus == 404) {
              send_http_err(c, mu.hopStatus);
            } else {
              send_http_err(c, 502);
            }
            sess_drop(s);
            break;
          }
          int fullBody = (mrc == 206 && !mu.failed && (mu.hopLen < 0 || mu.sentBytes == mu.hopLen));
          if (fullBody) {
            pthread_mutex_lock(&s->mu);
            s->multiOk = 1;
            pthread_mutex_unlock(&s->mu);
          }
          int keepNext = fullBody && mu.keepOut;
          sess_drop(s);
          if (keepNext) continue;
          break;
        }
        probe_gate_leave(s);
      }

      /* Local synthesis: all cached (nUncached == 0) or confirmed-multipart small uncached batch (1..4) */
      static const char *BND = "vc_mp_7a9c3e1b";
      char ph[VC_MAX_PARTS][320];
      int phLen[VC_MAX_PARTS];
      char tail[64];
      int tailLen = snprintf(tail, sizeof tail, "--%s--\r\n", BND);
      long long totalLen = tailLen;
      int fmtOk = tailLen > 0 && (size_t)tailLen < sizeof tail;
      for (int i = 0; i < nParts && fmtOk; i++) {
        phLen[i] = snprintf(ph[i], sizeof ph[i],
          "--%s\r\nContent-Type: %s\r\nContent-Range: bytes %lld-%lld/%lld\r\n\r\n",
          BND, ctype, parts[i].a, parts[i].b, size);
        if (phLen[i] <= 0 || (size_t)phLen[i] >= sizeof ph[i]) { fmtOk = 0; break; }
        long long add = (long long)phLen[i] + (parts[i].b - parts[i].a + 1) + 2;
        if (totalLen > LLONG_MAX - add) { fmtOk = 0; break; }
        totalLen += add;
      }
      char h[512];
      int hl = fmtOk ? snprintf(h, sizeof h,
        "HTTP/1.1 206 Partial Content\r\nContent-Type: multipart/byteranges; boundary=%s\r\n"
        "Content-Length: %lld\r\nConnection: %s\r\n\r\n",
        BND, totalLen, reqKeep ? "keep-alive" : "close") : -1;
      if (hl <= 0 || (size_t)hl >= sizeof h) { send_http_err(c, 502); sess_drop(s); break; }
      int ok = send_all_ex(c, h, (size_t)hl, &s->stop, 10);
      NetPipe *np = NULL;
      for (int i = 0; i < nParts && ok; i++) {
        ok = send_all_ex(c, ph[i], (size_t)phLen[i], &s->stop, 10)
          && serve_probe_span(s, c, &np, url, bhdr, parts[i].a, parts[i].b, buf, NULL, 0, NULL, NULL, 15, 0)
          && send_all_ex(c, "\r\n", 2, &s->stop, 10);
      }
      if (ok) ok = send_all_ex(c, tail, (size_t)tailLen, &s->stop, 10);
      probe_put(s, np);
      sess_drop(s);
      if (ok && reqKeep) continue;
      break;
    }

    long long from = nParts == 1 ? parts[0].a : 0;
    long long endPos = nParts == 1 ? parts[0].b : size - 1;
    long long spanLen = endPos - from + 1;
    int hasRange = nParts == 1;

    /* Explicitly bounded ranges (bytes=A-B or bytes=-N <= 64 MB) OR open-ended tail metadata reads (MKV Cues /
       MP4 moov at EOF while playback is earlier) take the non-disruptive probe fast-lane without pivoting stream_worker! */
    int isBoundedProbe = hasRange && (!rawRg[0].openEnd || rawRg[0].suffix) && spanLen <= VC_PROBE_MAX_B;
    int isTailProbe = hasRange && rawRg[0].openEnd && from > 0 && spanLen <= VC_KEEP_END
                   && size > 2 * VC_KEEP_END && playPosSnap + 2 * VC_KEEP_END < from;
    int isProbe = isBoundedProbe || isTailProbe;
    int keepThis = isBoundedProbe && reqKeep;

    /* Non-Range servers: advertise 200 OK on byte 0 so libVLC knows can_seek == false; 501 on uncached non-zero seek */
    if (rangeOk == 0 && !isBoundedProbe) {
      if (from > 0) {
        pthread_mutex_lock(&s->mu);
        long long av = rg_avail_at(s, from);
        pthread_mutex_unlock(&s->mu);
        if (av <= from) {
          send_http_err(c, 501);
          sess_drop(s);
          break;
        }
      } else {
        hasRange = 0;
        isProbe = 0;
        keepThis = 0;
      }
    }

    char h[512];
    int hl;
    if (hasRange) {
      hl = snprintf(h, sizeof h,
        "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\nAccept-Ranges: %s\r\n"
        "Content-Length: %lld\r\nContent-Range: bytes %lld-%lld/%lld\r\nConnection: %s\r\n\r\n",
        ctype, acceptRanges, spanLen, from, endPos, size, keepThis ? "keep-alive" : "close");
    } else {
      hl = snprintf(h, sizeof h,
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nAccept-Ranges: %s\r\n"
        "Content-Length: %lld\r\nConnection: close\r\n\r\n", ctype, acceptRanges, size);
    }
    if (hl <= 0 || (size_t)hl >= sizeof h) { send_http_err(c, 502); sess_drop(s); break; }

    /* Single bounded probe OR open-ended tail metadata probe (deferred 206 header commit propagates real upstream errors) */
    if (isProbe) {
      NetPipe *np = NULL;
      int hdrSent = 0, upStatus = 0;
      int ok = serve_probe_span(s, c, &np, url, bhdr, from, endPos, buf, h, (size_t)hl, &hdrSent, &upStatus,
                                isTailProbe ? 0 : 15, isTailProbe ? 1 : 0);
      probe_put(s, np);
      if (!ok && !hdrSent) {
        int st = (upStatus == 403 || upStatus == 404 || upStatus == 429 || upStatus == 501 || upStatus == 503) ? upStatus : 502;
        send_http_err(c, st);
        sess_drop(s);
        break;
      }
      sess_drop(s);
      if (ok && keepThis) continue;
      break;
    }

    /* Main playback stream: fail fast BEFORE committing 206 headers ONLY if permanently dead & uncached.
       If stream_worker was merely in transient backoff, wake it immediately on reconnect! */
    pthread_mutex_lock(&s->mu);
    int preErr = s->permDead && rg_avail_at(s, from) <= from;
    unsigned myCid = 0;
    if (!preErr) {
      myCid = ++s->clientSeq;
      lead_add(s, myCid);
      if (s->prodErr >= VC_MAX_PROD_ERR) {
        s->prodErr = 0;
        pthread_cond_broadcast(&s->cv);
      }
    }
    pthread_mutex_unlock(&s->mu);
    if (preErr) {
      send_http_err(c, 502);
      sess_drop(s);
      break;
    }

    if (!send_all_ex(c, h, (size_t)hl, &s->stop, 10)) {
      pthread_mutex_lock(&s->mu);
      lead_remove(s, myCid);
      pthread_cond_broadcast(&s->cv);
      pthread_mutex_unlock(&s->mu);
      sess_drop(s);
      break;
    }

    /* Pure consumer of disk cache + single-producer coordination */
    long long pos = from;
    int waitCounted = 0;
    NetPipe *passNp = NULL;
    while (pos <= endPos && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
      long long avail = -1;
      ssize_t r = read_cached_chunk(s, pos, endPos - pos + 1, buf, &avail, NULL);
      if (r > 0) {
        pthread_mutex_lock(&s->mu);
        if (waitCounted) { __atomic_sub_fetch(&s->waiters, 1, __ATOMIC_RELAXED); waitCounted = 0; }
        if (myCid == s->leadCid) {
          s->playPos = pos;
          if (s->wantPos >= 0 && s->wantOwner == myCid && s->wantPos <= pos) s->wantPos = -1;
        }
        /* Wake producer when playback nears end of cached stretch (never spin while pausedDisk/backoff/off) */
        if (!s->prodActive && !s->complete && !s->pausedDisk && !s->permDead && vcache_mode() > 0
            && s->backoffUntil <= mono_s() && avail > pos && (avail - pos) <= VC_MOBILE_LOW) {
          pthread_cond_broadcast(&s->cv);
        }
        pthread_mutex_unlock(&s->mu);

        if (!send_all_ex(c, buf, (size_t)r, &s->stop, 0)) break;
        pos += r;
        continue;
      }
      if (r < 0) break;

      /* Cache miss on main playback */
      pthread_mutex_lock(&s->mu);
      if (rg_avail_at(s, pos) > pos) { pthread_mutex_unlock(&s->mu); continue; }

      if (sock_closed(c)) {
        if (waitCounted) { __atomic_sub_fetch(&s->waiters, 1, __ATOMIC_RELAXED); waitCounted = 0; }
        pthread_mutex_unlock(&s->mu);
        break;
      }

      /* Disk full / cache turned off: stream a bounded 4 MB passthrough chunk (survives infinite pause,
         retries transient drops, updates playPos, and re-enters disk cache seamlessly if caching resumes!) */
      if (s->pausedDisk || vcache_mode() <= 0) {
        if (waitCounted) { __atomic_sub_fetch(&s->waiters, 1, __ATOMIC_RELAXED); waitCounted = 0; }
        if (s->wantOwner == myCid) s->wantPos = -1;
        if (myCid == s->leadCid) s->playPos = pos;
        int rok = s->rangeOk;
        long long nextC = rg_next_cached(s, pos);
        pthread_mutex_unlock(&s->mu);
        if (rok == 0 && pos > 0) break;

        long long chunkEnd = (rok == 0) ? endPos : (pos + 4 * VC_MB - 1);
        if (chunkEnd > endPos) chunkEnd = endPos;
        if (rok != 0 && nextC > pos && nextC - 1 < chunkEnd) chunkEnd = nextC - 1;
        if (!passNp) passNp = probe_take(s);
        if (!passNp) break;

        int tries = 0, sockDead = 0;
        while (pos <= chunkEnd && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) && !sock_closed(c)) {
          char phdr[700];
          build_hdrs(phdr, sizeof phdr, bhdr, pos, chunkEnd);
          ProbeCtx pu;
          memset(&pu, 0, sizeof pu);
          pu.s = s; pu.sock = c; pu.reqFrom = pos; pu.reqTo = chunkEnd; pu.curPos = pos;
          pu.maxWaitSec = 0; /* indefinite wait during paused playback */
          net_pipe_run(passNp, url, phdr, 0, probe_hdr, probe_body, &pu, 15, 10000);
          if (pu.sockErr) { sockDead = 1; break; }
          if (pu.curPos > pos) {
            pos = pu.curPos;
            tries = 0;
            pthread_mutex_lock(&s->mu);
            if (myCid == s->leadCid) s->playPos = pos;
            pthread_mutex_unlock(&s->mu);
            continue;
          }
          if (++tries >= 4) { sockDead = 1; break; }
          net_pipe_fresh(passNp);
          usleep((useconds_t)(300000 * tries));
        }
        if (sockDead) break;
        continue;
      }

      if (s->permDead || s->prodErr >= VC_MAX_PROD_ERR) {
        if (waitCounted) { __atomic_sub_fetch(&s->waiters, 1, __ATOMIC_RELAXED); waitCounted = 0; }
        pthread_mutex_unlock(&s->mu);
        break;
      }

      if (!waitCounted) { __atomic_add_fetch(&s->waiters, 1, __ATOMIC_RELAXED); waitCounted = 1; }

      /* ONLY the newest active main connection (myCid == leadCid) may drive playPos / wantPos / seekGen */
      int canLead = (myCid == s->leadCid);
      if (canLead) {
        s->playPos = pos;
        long long chaseDist = s->rateBps > 0 ? (long long)(s->rateBps * 0.4) : VC_CHASE_B;
        if (chaseDist < 256 * 1024) chaseDist = 256 * 1024;
        if (chaseDist > VC_CHASE_B) chaseDist = VC_CHASE_B;

        int chasing = s->prodActive && s->prodPos >= 0 && pos >= s->prodPos
                   && pos < s->prodEnd && (pos - s->prodPos) <= chaseDist;
        if (s->rangeOk == 1 && !chasing) {
          int prodOnTarget = !s->prodActive
            || (s->prodPos >= 0 && s->wantPos >= s->prodPos && s->wantPos < s->prodEnd
                && (s->wantPos - s->prodPos) <= chaseDist);
          int alreadyTargeting = s->wantPos >= 0 && pos >= s->wantPos && (pos - s->wantPos) <= chaseDist && prodOnTarget;
          if (!alreadyTargeting) {
            s->wantPos = pos;
            s->wantOwner = myCid;
            s->backoffUntil = 0;
            /* Unconditionally bump seekGen even when prodActive == 0 (eliminates unlocked-window livelock!) */
            __atomic_add_fetch(&s->seekGen, 1, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&s->cv);
          } else if (!s->prodActive && s->backoffUntil <= mono_s()) {
            s->wantOwner = myCid;
            pthread_cond_broadcast(&s->cv);
          }
        } else if (!s->prodActive && s->backoffUntil <= mono_s()) {
          s->wantPos = pos;
          s->wantOwner = myCid;
          pthread_cond_broadcast(&s->cv);
        }
      }

      cond_wait_ms(&s->cv, &s->mu, 80); /* 80 ms poll catches closed aborted scrubs promptly */
      pthread_mutex_unlock(&s->mu);
    }

    probe_put(s, passNp);
    if (waitCounted) __atomic_sub_fetch(&s->waiters, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&s->mu);
    lead_remove(s, myCid);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    sess_drop(s);
    break;
  }

done:
  free(buf);
  close(c);
  __atomic_sub_fetch(&gClients, 1, __ATOMIC_RELAXED);
  return NULL;
}

static void *accept_thread(void *arg) {
  int s = (int)(intptr_t)arg;
  for (;;) {
    int c = accept(s, NULL, NULL);
    if (c < 0) {
      int e = errno;
      if (e == EINTR || e == EAGAIN || e == EWOULDBLOCK || e == ECONNABORTED) continue;
      if (e == EMFILE || e == ENFILE) { usleep(100000); continue; }
      pthread_mutex_lock(&gMu);
      if (gSock == s) { gSock = -1; gPort = 0; }
      pthread_mutex_unlock(&gMu);
      close(s);
      return NULL;
    }
#ifdef FD_CLOEXEC
    (void)fcntl(c, F_SETFD, FD_CLOEXEC);
#endif
    if (__atomic_add_fetch(&gClients, 1, __ATOMIC_RELAXED) > VC_MAX_CLIENTS) {
      __atomic_sub_fetch(&gClients, 1, __ATOMIC_RELAXED);
      static const char busy[] =
        "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      char drain[512];
      (void)recv(c, drain, sizeof drain, MSG_DONTWAIT);
      (void)send(c, busy, sizeof busy - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
      shutdown(c, SHUT_WR);
      close(c);
      continue;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, client_thread, (void *)(intptr_t)c) == 0) pthread_detach(t);
    else {
      __atomic_sub_fetch(&gClients, 1, __ATOMIC_RELAXED);
      close(c);
    }
  }
}

static int srv_start(int *portOut) {
  pthread_mutex_lock(&gMu);
  if (gSock >= 0 && gPort > 0) {
    *portOut = gPort;
    pthread_mutex_unlock(&gMu);
    return 1;
  }
  int s0 = socket(AF_INET, SOCK_STREAM, 0);
  if (s0 < 0) { pthread_mutex_unlock(&gMu); return 0; }
#ifdef FD_CLOEXEC
  (void)fcntl(s0, F_SETFD, FD_CLOEXEC);
#endif
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;
  socklen_t al = sizeof a;
  if (bind(s0, (struct sockaddr *)&a, sizeof a) != 0
      || listen(s0, 64) != 0
      || getsockname(s0, (struct sockaddr *)&a, &al) != 0) {
    close(s0);
    pthread_mutex_unlock(&gMu);
    return 0;
  }
  int port = ntohs(a.sin_port);
  gPort = port;
  gSock = s0;
  pthread_t t;
  if (pthread_create(&t, NULL, accept_thread, (void *)(intptr_t)s0) != 0) {
    gSock = -1; gPort = 0;
    close(s0);
    pthread_mutex_unlock(&gMu);
    return 0;
  }
  pthread_detach(t);
  *portOut = port;
  pthread_mutex_unlock(&gMu);
  return 1;
}

/* ---- public API ---- */
static void *sweep_thread(void *arg) {
  (void)arg;
  plat_thread_background(15);
  char dir[1024];
  cache_dir(dir, sizeof dir);
  DIR *d = opendir(dir);
  if (!d) return NULL;
  char myPref[32];
  snprintf(myPref, sizeof myPref, "s%d_", (int)getpid());
  size_t prefLen = strlen(myPref);
  struct dirent *e;
  char p[1400];
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    if (!strncmp(e->d_name, myPref, prefLen)) continue;
    int n = snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
    if (n > 0 && (size_t)n < sizeof p) unlink(p);
  }
  closedir(d);
  return NULL;
}

void vcache_init(void) {
  vc_refresh_main_state(1);
  static int swept;
  if (swept) return;
  swept = 1;
  pthread_t t;
  if (pthread_create(&t, NULL, sweep_thread, NULL) == 0) pthread_detach(t);
}

void vcache_on_network_change(int online, int onWifi) {
  int prevOnline = __atomic_exchange_n(&gOnline, online ? 1 : 0, __ATOMIC_ACQ_REL);
  int prevWifi = __atomic_load_n(&gOnWifi, __ATOMIC_ACQUIRE);
  __atomic_store_n(&gNetPushed, 1, __ATOMIC_RELEASE);
  /* Brief offline roams (online == 0) must NOT flip gOnWifi -> 0 and trigger cellular gating */
  if (online) __atomic_store_n(&gOnWifi, onWifi ? 1 : 0, __ATOMIC_RELEASE);

  int changed = (online && !prevOnline) || (online && (onWifi ? 1 : 0) != prevWifi);
  if (!changed) return;

  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (s && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&s->mu);
    s->prodErr = 0;
    s->backoffUntil = 0;
    s->retryAfterUntil = 0;
    s->netFresh = 1;
    if (s->prodActive) __atomic_add_fetch(&s->seekGen, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
  }
  pthread_mutex_unlock(&gMu);
}

void vcache_set_background(int pausedBg) {
  int v = pausedBg ? 1 : 0;
  if (__atomic_exchange_n(&gBgPaused, v, __ATOMIC_ACQ_REL) == v) return;
  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (s && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&s->mu);
    if (!v) { s->prodErr = 0; s->backoffUntil = 0; }
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
  }
  pthread_mutex_unlock(&gMu);
}

static long long compute_budget(const char *dir, int mode, long long extraAvailBytes) {
  if (mode <= 0) return 0;
  long long freeMb = free_mb_at(dir);
  if (freeMb < 0) return 0;
  if (extraAvailBytes > 0) freeMb += extraAvailBytes / VC_MB;
  long long res = vc_reserve_mb();
  long long availMb = freeMb > res ? freeMb - res : 0;
  if (availMb < 128) return 0;
  long long capMb = mode == 1 ? 2048LL : mode == 2 ? 4096LL : 16384LL;
#ifdef VCACHE_TEST
  if (gTestBudgetMb > 0 && gTestBudgetMb < capMb) capMb = gTestBudgetMb;
#endif
  if (availMb < capMb) capMb = availMb;
  return capMb * VC_MB;
}

void vcache_settings_changed(void) {
  vc_refresh_main_state(1);
  int mode = vcache_mode();
  int metered = vcache_metered();
  char dir[1024];
  cache_dir(dir, sizeof dir);

  pthread_mutex_lock(&gMu);
  long long pend = gPendingFreeBytes;
  VcSess *s = gCur;
  if (s && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&s->mu);
    long long ownCached = s->cachedBytes;
    long long oldBud = s->budget;
    pthread_mutex_unlock(&s->mu);
    pthread_mutex_unlock(&gMu);

    long long bud = compute_budget(dir, mode, ownCached + pend);

    pthread_mutex_lock(&gMu);
    if (gCur == s && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
      pthread_mutex_lock(&s->mu);
      s->budget = bud;
      s->pausedDisk = (mode <= 0) ? 1 : 0;
      s->evictResetGen++;
      if (mode <= 0 || bud < oldBud || metered) {
        __atomic_add_fetch(&s->seekGen, 1, __ATOMIC_RELEASE);
      }
      pthread_cond_broadcast(&s->cv);
      pthread_mutex_unlock(&s->mu);
    }
    pthread_mutex_unlock(&gMu);
    return;
  }
  pthread_mutex_unlock(&gMu);
}

void vcache_close(void) {
  pthread_mutex_lock(&gMu);
  VcSess *old = gCur;
  gCur = NULL;
  long long got = 0, sz = 0;
  if (old) {
    pthread_mutex_lock(&old->mu);
    __atomic_store_n(&old->stop, 1, __ATOMIC_RELEASE);
    got = old->cachedBytes;
    sz = old->size;
    old->pendingAccounted = got;
    gPendingFreeBytes += got;
    pthread_cond_broadcast(&old->cv);
    pthread_mutex_unlock(&old->mu);
  }
  pthread_mutex_unlock(&gMu);
  if (!old) return;
  fprintf(stderr, "[vcache] closed (cached %.0f / %.0f MB)\n", (double)got / VC_MB, (double)sz / VC_MB);
  sess_drop(old);
}

void vcache_shutdown(void) {
  vcache_close();
  for (int i = 0; i < 40; i++) {
    pthread_mutex_lock(&gMu);
    int left = gActiveSess;
    pthread_mutex_unlock(&gMu);
    if (left == 0) break;
    usleep(10000);
  }
}

static void url_safe_name(const char *url, char *out, size_t cap) {
  out[0] = 0;
  const char *q = strpbrk(url, "?#");
  const char *sl = url;
  for (const char *p = url; *p && (!q || p < q); p++) if (*p == '/') sl = p + 1;
  size_t nl = q ? (size_t)(q - sl) : strlen(sl);
  if (!nl || nl > 96 || !memchr(sl, '.', nl)) return;
  size_t o = 0;
  for (size_t i = 0; i < nl && o + 1 < cap; i++) {
    unsigned char ch = (unsigned char)sl[i];
    if (isalnum(ch) || ch == '.' || ch == '_' || ch == '-') out[o++] = (char)ch;
  }
  out[o] = 0;
  /* Reject leading dot (".", "..", hidden dot-segments normalized by RFC 3986 clients -> 404) */
  if (out[0] == '.') out[0] = 0;
}

int vcache_open(const char *url, const char *reqHdrs, long long knownSize, char *outUrl, int cap) {
  vc_refresh_main_state(1);
  vcache_close();
  int mode = vcache_mode();
  if (mode <= 0 || !url || !outUrl || cap <= 0) return 0;
  if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return 0;
  if (!strncmp(url, "http://127.0.0.1", 16) || !strncmp(url, "http://localhost", 16)) return 0;
  if (strcasestr(url, ".m3u8") || strcasestr(url, ".m3u") || strcasestr(url, ".mpd")) return 0;

  char dir[1024];
  ensure_cache_dir(dir, sizeof dir);
  pthread_mutex_lock(&gMu);
  long long pend = gPendingFreeBytes;
  pthread_mutex_unlock(&gMu);
  long long budget = compute_budget(dir, mode, pend);
  if (budget <= 0) {
    fprintf(stderr, "[vcache] skipped: low storage (keeping %lld MB free)\n", vc_reserve_mb());
    return 0;
  }

  int port = 0;
  if (!srv_start(&port)) return 0;

  VcSess *s = calloc(1, sizeof *s);
  if (!s) return 0;
  if (strlen(url) >= sizeof s->url || (reqHdrs && strlen(reqHdrs) >= sizeof s->hdrs)) {
    free(s);
    return 0;
  }

  pthread_mutex_lock(&gMu);
  unsigned sid = gNextId++;
  if (sid == 0) sid = gNextId++;
  pthread_mutex_unlock(&gMu);

  char fname[104], tmpOut[256];
  url_safe_name(url, fname, sizeof fname);
  int outLen = fname[0]
    ? snprintf(tmpOut, sizeof tmpOut, "http://127.0.0.1:%d/v/%u/%s", port, sid, fname)
    : snprintf(tmpOut, sizeof tmpOut, "http://127.0.0.1:%d/v/%u", port, sid);
  if (outLen <= 0 || outLen >= cap || (size_t)outLen >= sizeof tmpOut) {
    free(s);
    return 0;
  }

  pthread_mutex_init(&s->mu, NULL);
  cond_init_mono(&s->cv);
  pthread_rwlock_init(&s->ioLock, NULL);
  pthread_mutex_init(&s->probeMu, NULL);
  s->id = sid;
  s->fd = -1;
  s->rangeOk = -1;
  s->multiOk = -1;
  s->wantPos = -1;
  s->prodPos = -1;
  s->prodEnd = -1;
  s->size = (knownSize > 0 && knownSize <= VC_MAX_FILE_SIZE) ? knownSize : 0;
  s->budget = budget;
  memcpy(s->url, url, strlen(url) + 1);
  if (reqHdrs) memcpy(s->hdrs, reqHdrs, strlen(reqHdrs) + 1);

  char path[1152];
  int pn = snprintf(path, sizeof path, "%s/s%d_%u.bin", dir, (int)getpid(), s->id);
  if (pn <= 0 || (size_t)pn >= sizeof path) {
    pthread_mutex_destroy(&s->probeMu); pthread_rwlock_destroy(&s->ioLock);
    pthread_mutex_destroy(&s->mu); pthread_cond_destroy(&s->cv);
    free(s);
    return 0;
  }
  int flags = O_CREAT | O_RDWR | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
  flags |= O_CLOEXEC;
#endif
  s->fd = open(path, flags, 0600);
  if (s->fd < 0) {
    fprintf(stderr, "[vcache] cannot open s%d_%u.bin: %s\n", (int)getpid(), s->id, strerror(errno));
    pthread_mutex_destroy(&s->probeMu); pthread_rwlock_destroy(&s->ioLock);
    pthread_mutex_destroy(&s->mu); pthread_cond_destroy(&s->cv);
    free(s);
    return 0;
  }
  unlink(path);
  int cachedPunch = __atomic_load_n(&gCanPunchCache, __ATOMIC_ACQUIRE);
  s->canPunch = cachedPunch >= 0 ? cachedPunch : 0; /* stream_worker probes once off UI thread if < 0 */
  s->refs = 2; /* 1 for gCur + 1 for stream_worker */

  pthread_mutex_lock(&gMu);
  gActiveSess++;
  gCur = s;
  pthread_mutex_unlock(&gMu);

  pthread_t prod;
  if (pthread_create(&prod, NULL, stream_worker, s) == 0) {
    pthread_detach(prod);
  } else {
    sess_drop(s);
    vcache_close();
    return 0;
  }

  memcpy(outUrl, tmpOut, (size_t)outLen + 1);
  fprintf(stderr, "[vcache] ready on 127.0.0.1:%d/v/%u (mode %d, budget %lld MB)\n",
    port, sid, mode, budget / VC_MB);
  return 1;
}

int vcache_active(void) {
  pthread_mutex_lock(&gMu);
  int on = gCur != NULL && !__atomic_load_n(&gCur->stop, __ATOMIC_ACQUIRE);
  pthread_mutex_unlock(&gMu);
  return on;
}

int vcache_stats(VcacheStats *out) {
  if (!out) return 0;
  memset(out, 0, sizeof *out);
  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (!s || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&gMu);
    return 0;
  }
  pthread_mutex_lock(&s->mu);
  out->active = 1;
  out->size = s->size;
  out->cached = s->cachedBytes;
  out->rateBps = s->prodActive ? s->rateBps : 0;
  out->complete = s->complete;
  out->pausedMobile = s->pausedMobile;
  if (s->size > 0) {
    int n = 0;
    long long minSpan = VC_MB;
    long long mergeGap = 256 * 1024; /* never visually bridge multi-MB uncached holes */
    long long lastEndB = -1;
    for (int i = 0; i < s->nrg && n < 32; i++) {
      long long len = s->rg[i].b - s->rg[i].a;
      if (len < minSpan && s->rg[i].b < s->size) continue;
      float f0 = (float)((double)s->rg[i].a / (double)s->size);
      float f1 = (float)((double)s->rg[i].b / (double)s->size);
      if (n > 0 && lastEndB >= 0 && s->rg[i].a - lastEndB <= mergeGap) {
        out->rg[n - 1][1] = f1;
        lastEndB = s->rg[i].b;
      } else {
        out->rg[n][0] = f0;
        out->rg[n][1] = f1;
        lastEndB = s->rg[i].b;
        n++;
      }
    }
    out->nrg = n;
  }
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&gMu);
  return 1;
}

int vcache_has_range(long long off, long long minBytes) {
  if (off < 0) return 0;
  if (minBytes < 1) minBytes = 1;
  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (!s || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&gMu);
    return 0;
  }
  pthread_mutex_lock(&s->mu);
  int hit = 0;
  if (s->size > 0 && off < s->size) {
    long long avail = rg_avail_at(s, off);
    if (avail > off && (avail - off >= minBytes || avail >= s->size)) hit = 1;
  }
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&gMu);
  return hit;
}

int vcache_has_frac(double frac) {
  if (!(frac >= 0.0 && frac <= 1.0)) return 0;
  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (!s || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&gMu);
    return 0;
  }
  pthread_mutex_lock(&s->mu);
  int hit = 0;
  if (s->size > 0) {
    long long pos = (long long)(frac * (double)s->size);
    if (pos >= s->size) pos = s->size - 1;
    long long avail = rg_avail_at(s, pos);
    if (avail > pos && (avail - pos >= VC_HIT_MIN_B || avail >= s->size)) hit = 1;
  }
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&gMu);
  return hit;
}

long long vcache_ahead_bytes(void) {
  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (!s || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&gMu);
    return -1;
  }
  pthread_mutex_lock(&s->mu);
  if (s->pausedDisk || vcache_mode() <= 0) {
    pthread_mutex_unlock(&s->mu);
    pthread_mutex_unlock(&gMu);
    return -1; /* passthrough mode: report unknown so callers fall back to libVLC buffer state */
  }
  long long ahead = 0;
  if (s->size > 0) {
    if (s->complete) {
      ahead = s->size > s->playPos ? s->size - s->playPos : 0;
    } else {
      long long av = rg_avail_at(s, s->playPos);
      if (av > s->playPos) ahead = av - s->playPos;
    }
  }
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&gMu);
  return ahead;
}

int vcache_starving(void) {
  pthread_mutex_lock(&gMu);
  VcSess *s = gCur;
  if (!s || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&gMu);
    return 0;
  }
  pthread_mutex_lock(&s->mu);
  double now = mono_s();
  int st = __atomic_load_n(&s->waiters, __ATOMIC_RELAXED) > 0
        || s->prodErr > 0
        || s->backoffUntil > now
        || s->retryAfterUntil > now;
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&gMu);
  return st;
}
