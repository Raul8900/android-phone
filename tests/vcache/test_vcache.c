/* Standalone unit, adversarial HTTP/RFC 7233, TOCTOU stress, and loopback integration test
   for src/core/vcache.c (compiled with -DVCACHE_TEST). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- stubs for store / plat / wifi ---- */
static char gDataDir[512];
static char gVcMode[32] = "smart";
static int  gVcMobile = 0;
static int  gWifi = 1;
static int  gStoreCallsOnWorker = 0;
static pthread_t gMainTid;

const char *store_data_dir(void) { return gDataDir; }
const char *store_get(const char *k, const char *def) {
  if (!pthread_equal(pthread_self(), gMainTid))
    __atomic_add_fetch(&gStoreCallsOnWorker, 1, __ATOMIC_RELAXED);
  if (!strcmp(k, "videoCache")) return gVcMode;
  return def;
}
int store_bool(const char *k, int def) {
  if (!pthread_equal(pthread_self(), gMainTid))
    __atomic_add_fetch(&gStoreCallsOnWorker, 1, __ATOMIC_RELAXED);
  if (!strcmp(k, "videoCacheMobile")) return gVcMobile;
  return def;
}
void plat_thread_background(int niceVal) { (void)niceVal; }
int vc_test_on_wifi(void) { return __atomic_load_n(&gWifi, __ATOMIC_ACQUIRE); }

/* ---- mock NetPipe (deterministic virtual file + fault injection + leak counters) ---- */
#include "core/net.h"

static long long gFileSize = 16LL * 1024 * 1024;
static int gMockStatus = 206;
static int gMockForce200OnNonZero = 0; /* returns 200 OK Content-Length: 42 text/plain when from > 0 */
static int gMockWrongCR = 0;           /* returns Content-Range starting at 0 even when from > 0 */
static int gMockDropAfter = 0;         /* abort transfer after N bytes (simulates mid-stream drop) */
static int gMockFailFirstN = 0;        /* first N requests return 503 text/html before succeeding */
static int gMockMultiOk = 1;           /* 1: supports upstream multipart/byteranges, 0: replies 200 OK */
static char gMockCtype[64] = "video/x-matroska";
static int gChunkDelayUs = 0;
static int gMockRetryAfter = 0;        /* injects Retry-After: N header on 429/503 */
static int gMockChunked200 = 0;        /* omits Content-Length on 200 OK */
static int gMockSilentStallAfter = 0;  /* stalls after N bytes while sending (NULL,0) heartbeats until fresh pipe */
static int gMockTruncMulti = 0;        /* truncates upstream multipart body mid-stream */
static int gMockProbeDelayMs = 0;      /* artificial delay on bounded probes */
static int gMockFail429Count = 0;      /* returns 429 on next N non-init requests */
static int gMockPerm403AfterInit = 0;  /* returns 403 on non-init requests */
static int gMockInitSeen = 0;
static int gPipesAlloc = 0, gPipesFreed = 0;
static int gPipeCalls = 0, gProdCalls = 0, gMultiUpCalls = 0, gPipeFreshCalls = 0;
static int gTinyRangeCalls = 0, gActiveUpProbes = 0, gPeakUpProbes = 0;
static long long gUpstreamBytes = 0;

struct NetPipe { int id; int fresh; };

static unsigned char pattern_byte(long long off) {
  return (unsigned char)((off * 131LL + (off >> 8) * 17LL + (off >> 16) * 53LL) & 0xFF);
}

NetPipe *net_pipe_new(void) {
  NetPipe *p = calloc(1, sizeof *p);
  if (p) p->id = __atomic_add_fetch(&gPipesAlloc, 1, __ATOMIC_RELAXED);
  return p;
}
void net_pipe_fresh(NetPipe *p) {
  if (p) { p->fresh = 1; __atomic_add_fetch(&gPipeFreshCalls, 1, __ATOMIC_RELAXED); }
}
void net_pipe_free(NetPipe *p) {
  if (!p) return;
  __atomic_add_fetch(&gPipesFreed, 1, __ATOMIC_RELAXED);
  free(p);
}

int net_pipe_run(NetPipe *p, const char *url, const char *headers, int head,
                 NetHdrSink hs, NetSink sink, void *ud, int stallSec, long connectMs) {
  (void)url; (void)stallSec; (void)connectMs;
  int wasFresh = p ? p->fresh : 0;
  if (p) p->fresh = 0;
  __atomic_add_fetch(&gPipeCalls, 1, __ATOMIC_RELAXED);

  long long fsz = __atomic_load_n(&gFileSize, __ATOMIC_ACQUIRE);

  /* Fault injection: transient 503 text/html on first N attempts */
  int fn = __atomic_load_n(&gMockFailFirstN, __ATOMIC_ACQUIRE);
  if (fn > 0 && __atomic_sub_fetch(&gMockFailFirstN, 1, __ATOMIC_ACQ_REL) >= 0) {
    char h[128];
    hs("HTTP/1.1 503 Service Unavailable\r\n", ud);
    int ra = __atomic_load_n(&gMockRetryAfter, __ATOMIC_ACQUIRE);
    if (ra > 0) { snprintf(h, sizeof h, "Retry-After: %d\r\n", ra); hs(h, ud); }
    hs("Content-Type: text/html\r\n", ud);
    hs("Content-Length: 11\r\n", ud);
    hs("\r\n", ud);
    if (!head && sink) sink((const unsigned char *)"unavailable", 11, ud);
    return 503;
  }

  /* Post-init fault injections (429 with Retry-After or permanent 403) */
  if (__atomic_load_n(&gMockInitSeen, __ATOMIC_ACQUIRE)) {
    int f429 = __atomic_load_n(&gMockFail429Count, __ATOMIC_ACQUIRE);
    if (f429 > 0 && __atomic_sub_fetch(&gMockFail429Count, 1, __ATOMIC_ACQ_REL) >= 0) {
      char h[128];
      hs("HTTP/1.1 429 Too Many Requests\r\n", ud);
      int ra = __atomic_load_n(&gMockRetryAfter, __ATOMIC_ACQUIRE);
      if (ra > 0) { snprintf(h, sizeof h, "Retry-After: %d\r\n", ra); hs(h, ud); }
      hs("Content-Length: 0\r\n", ud);
      hs("\r\n", ud);
      return 429;
    }
    if (__atomic_load_n(&gMockPerm403AfterInit, __ATOMIC_ACQUIRE)) {
      hs("HTTP/1.1 403 Forbidden\r\n", ud);
      hs("Content-Length: 0\r\n", ud);
      hs("\r\n", ud);
      return 403;
    }
  }

  /* Detect upstream multi-range header (contains ',') */
  const char *rg = headers ? strstr(headers, "Range: bytes=") : NULL;
  const char *nl = rg ? strpbrk(rg, "\r\n") : NULL;
  const char *comma = rg ? strchr(rg, ',') : NULL;
  if (rg && comma && (!nl || comma < nl)) {
    __atomic_add_fetch(&gMultiUpCalls, 1, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&gMockMultiOk, __ATOMIC_ACQUIRE)) {
      char h[256];
      hs("HTTP/1.1 200 OK\r\n", ud);
      snprintf(h, sizeof h, "Content-Type: %s\r\n", gMockCtype); hs(h, ud);
      snprintf(h, sizeof h, "Content-Length: %lld\r\n", fsz); hs(h, ud);
      hs("\r\n", ud);
      unsigned char z[1024]; memset(z, 0, sizeof z);
      if (!head && sink) sink(z, sizeof z, ud);
      return -1;
    }
    /* Synthesize RFC 7233 multipart/byteranges from upstream */
    long long sa[32], sb[32]; int np = 0;
    const char *q = rg + 13;
    while (q && (!nl || q < nl) && np < 32) {
      char *ep = NULL;
      long long a = strtoll(q, &ep, 10);
      if (!ep || *ep != '-') break;
      long long b = strtoll(ep + 1, &ep, 10);
      if (b >= fsz) b = fsz - 1;
      if (a >= 0 && b >= a) { sa[np] = a; sb[np] = b; np++; }
      q = (ep && *ep == ',') ? ep + 1 : NULL;
    }
    static const char *BND = "up_bnd_42";
    char ph[32][256]; int phl[32];
    char tail[64]; int tl = snprintf(tail, sizeof tail, "--%s--\r\n", BND);
    long long tot = tl;
    for (int i = 0; i < np; i++) {
      phl[i] = snprintf(ph[i], sizeof ph[i], "--%s\r\nContent-Type: %s\r\nContent-Range: bytes %lld-%lld/%lld\r\n\r\n",
                        BND, gMockCtype, sa[i], sb[i], fsz);
      tot += phl[i] + (sb[i] - sa[i] + 1) + 2;
    }
    char h[256];
    hs("HTTP/1.1 206 Partial Content\r\n", ud);
    snprintf(h, sizeof h, "Content-Type: multipart/byteranges; boundary=%s\r\n", BND); hs(h, ud);
    snprintf(h, sizeof h, "Content-Length: %lld\r\n", tot); hs(h, ud);
    hs("\r\n", ud);
    if (head) return 206;
    int truncM = __atomic_load_n(&gMockTruncMulti, __ATOMIC_ACQUIRE);
    unsigned char chunk[16384];
    for (int i = 0; i < np; i++) {
      if (!sink((const unsigned char *)ph[i], (size_t)phl[i], ud)) return -1;
      if (truncM) return 0; /* truncated mid-multipart! */
      long long pos = sa[i];
      while (pos <= sb[i]) {
        long long n = sb[i] - pos + 1;
        if (n > (long long)sizeof chunk) n = (long long)sizeof chunk;
        for (long long k = 0; k < n; k++) chunk[k] = pattern_byte(pos + k);
        if (!sink(chunk, (size_t)n, ud)) return -1;
        pos += n;
      }
      if (!sink((const unsigned char *)"\r\n", 2, ud)) return -1;
    }
    if (!sink((const unsigned char *)tail, (size_t)tl, ud)) return -1;
    return 206;
  }

  long long from = 0, to = fsz - 1;
  int openEnd = 1;
  if (rg) {
    rg += 13;
    char *ep = NULL;
    from = strtoll(rg, &ep, 10);
    if (ep && *ep == '-' && ep[1] >= '0' && ep[1] <= '9') {
      to = strtoll(ep + 1, NULL, 10);
      openEnd = 0;
    }
  }
  if (openEnd) {
    __atomic_add_fetch(&gProdCalls, 1, __ATOMIC_RELAXED);
  } else {
    if (to - from + 1 < 512 * 1024 && from > 0 && to < fsz - 1)
      __atomic_add_fetch(&gTinyRangeCalls, 1, __ATOMIC_RELAXED);
    int curP = __atomic_add_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL);
    int prevPeak = __atomic_load_n(&gPeakUpProbes, __ATOMIC_RELAXED);
    while (curP > prevPeak && !__atomic_compare_exchange_n(&gPeakUpProbes, &prevPeak, curP, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    int pd = __atomic_load_n(&gMockProbeDelayMs, __ATOMIC_ACQUIRE);
    if (pd > 0) usleep((useconds_t)pd * 1000u);
  }
  if (to >= fsz) to = fsz - 1;

  if (__atomic_load_n(&gMockForce200OnNonZero, __ATOMIC_ACQUIRE) && from > 0) {
    hs("HTTP/1.1 200 OK\r\n", ud);
    hs("Content-Type: text/plain\r\n", ud);
    hs("Content-Length: 42\r\n", ud);
    hs("\r\n", ud);
    unsigned char msg[42]; memset(msg, 'x', sizeof msg);
    if (!head && sink && !sink(msg, sizeof msg, ud)) { if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL); return -1; }
    if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL);
    return 200;
  }

  int st = __atomic_load_n(&gMockStatus, __ATOMIC_ACQUIRE);
  char h[256];
  if (st >= 400) {
    snprintf(h, sizeof h, "HTTP/1.1 %d Error\r\n", st); hs(h, ud);
    hs("Content-Length: 0\r\n", ud);
    hs("\r\n", ud);
    if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL);
    return st;
  }
  if (fsz <= 0) {
    hs("HTTP/1.1 200 OK\r\n", ud);
    snprintf(h, sizeof h, "Content-Type: %s\r\n", gMockCtype); hs(h, ud);
    hs("Content-Length: 0\r\n", ud);
    hs("\r\n", ud);
    if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL);
    return 200;
  }
  if (st == 200) {
    from = 0; to = fsz - 1;
    hs("HTTP/1.1 200 OK\r\n", ud);
    snprintf(h, sizeof h, "Content-Type: %s\r\n", gMockCtype); hs(h, ud);
    if (!__atomic_load_n(&gMockChunked200, __ATOMIC_ACQUIRE)) {
      snprintf(h, sizeof h, "Content-Length: %lld\r\n", fsz); hs(h, ud);
    } else {
      hs("Transfer-Encoding: chunked\r\n", ud);
    }
    hs("\r\n", ud);
  } else {
    long long crFrom = __atomic_load_n(&gMockWrongCR, __ATOMIC_ACQUIRE) ? 0 : from;
    long long crTo = crFrom + (to - from);
    hs("HTTP/1.1 206 Partial Content\r\n", ud);
    snprintf(h, sizeof h, "Content-Type: %s\r\n", gMockCtype); hs(h, ud);
    hs("Accept-Ranges: bytes\r\n", ud);
    /* Exercise RFC 7233 case-insensitive "Bytes" unit too */
    snprintf(h, sizeof h, "Content-Range: Bytes %lld-%lld/%lld\r\n", crFrom, crTo, fsz); hs(h, ud);
    snprintf(h, sizeof h, "Content-Length: %lld\r\n", to - from + 1); hs(h, ud);
    hs("\r\n", ud);
  }
  __atomic_store_n(&gMockInitSeen, 1, __ATOMIC_RELEASE);
  if (head) { if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL); return st; }

  int dropAt = __atomic_load_n(&gMockDropAfter, __ATOMIC_ACQUIRE);
  int stallAt = __atomic_load_n(&gMockSilentStallAfter, __ATOMIC_ACQUIRE);
  unsigned char chunk[32768];
  long long pos = from, sent = 0;
  while (pos <= to) {
    long long n = to - pos + 1;
    if (n > (long long)sizeof chunk) n = (long long)sizeof chunk;
    if (dropAt > 0 && sent + n > dropAt) n = dropAt - sent;
    if (stallAt > 0 && !wasFresh && sent + n > stallAt) n = stallAt - sent;
    if (n <= 0) {
      if (stallAt > 0 && !wasFresh) {
        /* Simulate silent upstream hang: pump (NULL,0) progress heartbeats every 50 ms until aborted! */
        for (int q = 0; q < 200; q++) {
          if (!sink(NULL, 0, ud)) { if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL); return -1; }
          usleep(50000);
        }
      }
      if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL);
      return 0; /* simulated TCP drop */
    }
    for (long long i = 0; i < n; i++) chunk[i] = pattern_byte(pos + i);
    if (!sink(chunk, (size_t)n, ud)) { if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL); return -1; }
    pos += n; sent += n;
    __atomic_add_fetch(&gUpstreamBytes, n, __ATOMIC_RELAXED);
    if (dropAt > 0 && sent >= dropAt) { if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL); return 0; }
    int d = __atomic_load_n(&gChunkDelayUs, __ATOMIC_ACQUIRE);
    if (d > 0) usleep((useconds_t)d);
  }
  if (!openEnd) __atomic_sub_fetch(&gActiveUpProbes, 1, __ATOMIC_ACQ_REL);
  return st;
}

/* Pull in implementation directly for both white-box range tests and full loopback tests */
#include "core/vcache.c"

/* ---- tiny loopback HTTP client helpers ---- */
typedef struct {
  int status;
  char hdr[2048];
  unsigned char *body;
  size_t len;
} HttpResp;

static int parse_url_port_path(const char *url, int *portOut, char *pathOut, size_t pathCap) {
  int port = 0;
  char path[256] = "";
  if (sscanf(url, "http://127.0.0.1:%d%255s", &port, path) != 2) return 0;
  *portOut = port;
  snprintf(pathOut, pathCap, "%s", path);
  return 1;
}

static int http_raw(int port, const char *rawReq, size_t rawLen, HttpResp *out) {
  memset(out, 0, sizeof *out);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  struct timeval tv = { 5, 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((unsigned short)port);
  if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return 0; }
  if (!send_all(fd, rawReq, rawLen)) { close(fd); return 0; }

  size_t cap = 65536, tot = 0;
  unsigned char *raw = malloc(cap);
  if (!raw) { close(fd); return 0; }
  for (;;) {
    if (tot + 32768 > cap) {
      cap *= 2;
      unsigned char *nr = realloc(raw, cap);
      if (!nr) { free(raw); close(fd); return 0; }
      raw = nr;
    }
    ssize_t k = recv(fd, raw + tot, cap - tot, 0);
    if (k <= 0) {
      if (k < 0 && errno == EINTR) continue;
      break;
    }
    tot += (size_t)k;
  }
  close(fd);
  unsigned char *sep = memmem(raw, tot, "\r\n\r\n", 4);
  if (!sep) { free(raw); return 0; }
  size_t hl = (size_t)(sep - raw);
  if (hl >= sizeof out->hdr) hl = sizeof out->hdr - 1;
  memcpy(out->hdr, raw, hl);
  out->hdr[hl] = 0;
  sscanf(out->hdr, "HTTP/%*s %d", &out->status);
  size_t bl = tot - (size_t)(sep + 4 - raw);
  out->body = malloc(bl + 1);
  if (!out->body) { free(raw); return 0; }
  if (bl) memcpy(out->body, sep + 4, bl);
  out->body[bl] = 0;
  out->len = bl;
  free(raw);
  return 1;
}

static int http_req(const char *url, const char *method, const char *rangeHdr, HttpResp *out) {
  int port = 0; char path[256] = "";
  if (!parse_url_port_path(url, &port, path, sizeof path)) return 0;
  char req[2048];
  int rl = rangeHdr
    ? snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: %s\r\nConnection: close\r\n\r\n", method, path, rangeHdr)
    : snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", method, path);
  if (rl <= 0 || (size_t)rl >= sizeof req) return 0;
  return http_raw(port, req, (size_t)rl, out);
}

static int verify_bytes(const unsigned char *buf, long long off, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (buf[i] != pattern_byte(off + (long long)i)) return 0;
  }
  return 1;
}

static void reset_mocks(void) {
  __atomic_store_n(&gFileSize, 16LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockStatus, 206, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockForce200OnNonZero, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockWrongCR, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockDropAfter, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockFailFirstN, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockMultiOk, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockRetryAfter, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockChunked200, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockSilentStallAfter, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockTruncMulti, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockProbeDelayMs, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockFail429Count, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockPerm403AfterInit, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockInitSeen, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gWifi, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&gPipeCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gProdCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMultiUpCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gPipeFreshCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gTinyRangeCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gActiveUpProbes, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gPeakUpProbes, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gUpstreamBytes, 0, __ATOMIC_RELEASE);
  gVcMobile = 0;
  gTestBudgetMb = -1;
  snprintf(gVcMode, sizeof gVcMode, "smart");
  snprintf(gMockCtype, sizeof gMockCtype, "video/x-matroska");
  vcache_set_background(0);
  vcache_on_network_change(1, 1);
}

static void wait_all_pipes_freed(void) {
  for (int i = 0; i < 80; i++) {
    int a = __atomic_load_n(&gPipesAlloc, __ATOMIC_ACQUIRE);
    int f = __atomic_load_n(&gPipesFreed, __ATOMIC_ACQUIRE);
    if (a == f) break;
    usleep(25000);
  }
}

static int gPass = 0, gFail = 0;
#define CHECK(name, cond) do { \
  if (cond) { printf("ok   %s\n", name); gPass++; } \
  else { printf("FAIL %s (line %d)\n", name, __LINE__); gFail++; } \
} while (0)

/* ---- 1. white-box range, eviction, alignment, and parser tests ---- */
static void test_ranges_and_parsers(void) {
  VcSess s;
  memset(&s, 0, sizeof s);
  s.size = 100 * VC_MB;
  s.canPunch = 1;
  s.fd = 1;

  rg_add(&s, 10 * VC_MB, 20 * VC_MB);
  rg_add(&s, 30 * VC_MB, 40 * VC_MB);
  rg_add(&s, 20 * VC_MB, 30 * VC_MB);
  CHECK("rg_add merges adjacent intervals", s.nrg == 1 && s.rg[0].a == 10 * VC_MB && s.rg[0].b == 40 * VC_MB && s.cachedBytes == 30 * VC_MB);
  CHECK("rg_avail_at hit & miss", rg_avail_at(&s, 15 * VC_MB) == 40 * VC_MB && rg_avail_at(&s, 5 * VC_MB) == -1 && rg_avail_at(&s, 40 * VC_MB) == -1);
  CHECK("rg_next_cached before & inside", rg_next_cached(&s, 0) == 10 * VC_MB && rg_next_cached(&s, 15 * VC_MB) == 15 * VC_MB && rg_next_cached(&s, 50 * VC_MB) == 100 * VC_MB);

  long long gs = 0, ge = 0;
  CHECK("rg_next_gap forward", rg_next_gap_ex(&s, 12 * VC_MB, 1, &gs, &ge) && gs == 40 * VC_MB && ge == 100 * VC_MB);
  rg_add(&s, 40 * VC_MB, 100 * VC_MB);
  CHECK("rg_next_gap wraps when wrap=1", rg_next_gap_ex(&s, 50 * VC_MB, 1, &gs, &ge) && gs == 0 && ge == 10 * VC_MB);
  CHECK("rg_next_gap does NOT wrap when wrap=0", !rg_next_gap_ex(&s, 50 * VC_MB, 0, &gs, &ge));

  /* Head + tail preservation + 64 KB alignment */
  rg_add(&s, 0, 100 * VC_MB);
  CHECK("complete flag set at 100%", s.complete == 1 && s.cachedBytes == 100 * VC_MB);
  long long ea = 0, eb = 0, al = vc_align_bytes();
  CHECK("evict behind preserves head VC_KEEP_END and aligns to 64 KB",
        pick_evict_slice_ex(&s, 60 * VC_MB, 16 * VC_MB, al, 0, &ea, &eb)
        && ea == VC_KEEP_END && eb == VC_KEEP_END + 16 * VC_MB && (ea % al) == 0 && (eb % al) == 0);
  rg_cut(&s, ea, eb);
  CHECK("rg_cut splits cleanly and clears complete", s.nrg == 2 && s.complete == 0 && s.cachedBytes == 84 * VC_MB);

  /* Right-trim rounding UP in allowAhead must never dip below guardHi */
  VcSess s2;
  memset(&s2, 0, sizeof s2);
  s2.size = 100 * VC_MB;
  s2.canPunch = 1;
  s2.fd = 1;
  rg_add(&s2, 50 * VC_MB, 100 * VC_MB);
  CHECK("evict ahead fallback on backward seek preserves tail",
        pick_evict_slice_ex(&s2, 10 * VC_MB, 16 * VC_MB, al, 2, &ea, &eb)
        && eb == s2.size - VC_KEEP_END && ea >= 50 * VC_MB && (ea % al) == 0 && eb - ea == 16 * VC_MB);

  /* rg_cut at VC_MAX_RG preserves tail interval! */
  VcSess s3;
  memset(&s3, 0, sizeof s3);
  s3.size = 2000 * VC_MB;
  for (int i = 0; i < VC_MAX_RG; i++) rg_add(&s3, (long long)i * 4 * VC_MB, (long long)i * 4 * VC_MB + 3 * VC_MB);
  long long tailEnd = s3.rg[VC_MAX_RG - 1].b;
  rg_cut(&s3, 1 * VC_MB, 2 * VC_MB); /* splits rg[0] at full capacity */
  CHECK("rg_cut at VC_MAX_RG preserves tail interval",
        s3.nrg == VC_MAX_RG && s3.rg[s3.nrg - 1].b == tailEnd);

  /* Coalesce overlapping & nearby multipart parts */
  VcRg mp[4] = { { 5000, 6000 }, { 100, 500 }, { 300, 900 }, { 1000, 1500 } };
  int cm = coalesce_parts(mp, 4, 256);
  CHECK("coalesce_parts sorts and merges overlapping/nearby ranges",
        cm == 2 && mp[0].a == 100 && mp[0].b == 1500 && mp[1].a == 5000 && mp[1].b == 6000);

  /* Strict Content-Range parser (case-insensitive Bytes) */
  long long ca, cb, ct;
  CHECK("parse_content_range accepts case-insensitive Bytes",
        parse_content_range(" Bytes 10-99/1000\r\n", &ca, &cb, &ct) && ca == 10 && cb == 99 && ct == 1000);
  CHECK("parse_content_range rejects inverted / truncated ranges",
        !parse_content_range("bytes 99-10/1000", &ca, &cb, &ct)
        && !parse_content_range("bytes 0-100/50", &ca, &cb, &ct)
        && !parse_content_range("items 0-10/100", &ca, &cb, &ct));

  /* Strict Range header parser */
  RawRange rr[VC_MAX_PARTS];
  CHECK("parse_ranges rejects bogus units and malformed tails",
        parse_ranges("GET /v/1 HTTP/1.1\r\nRange: mybytes=0-10\r\n", rr, VC_MAX_PARTS) == 0
        && parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=10-abc\r\n", rr, VC_MAX_PARTS) == 0
        && parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=10--20\r\n", rr, VC_MAX_PARTS) == 0
        && parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=100-50\r\n", rr, VC_MAX_PARTS) == 0
        && parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=0-10xyz\r\n", rr, VC_MAX_PARTS) == 0);
  CHECK("parse_ranges keeps bytes=-0 for 416",
        parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=-0\r\n", rr, VC_MAX_PARTS) == 1 && rr[0].suffix == 1 && rr[0].a == 0);
  CHECK("parse_ranges distinguishes open-ended vs bounded",
        parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=0-\r\n", rr, VC_MAX_PARTS) == 1 && rr[0].openEnd == 1
        && parse_ranges("GET /v/1 HTTP/1.1\r\nRange: bytes=0-1023\r\n", rr, VC_MAX_PARTS) == 1 && rr[0].openEnd == 0);
}

/* ---- 2. full fill, single-writer proof, unlinked inode, keep-alive, and input validation ---- */
static void test_full_fill_and_probes(void) {
  reset_mocks();
  __atomic_store_n(&gChunkDelayUs, 150, __ATOMIC_RELEASE);

  /* Input validation */
  char tiny[8], url[512];
  CHECK("vcache_open rejects NULL/non-HTTP/HLS/DASH/tiny buffer",
        !vcache_open(NULL, NULL, 0, url, sizeof url)
        && !vcache_open("ftp://example.com/a.mkv", NULL, 0, url, sizeof url)
        && !vcache_open("https://example.com/a.m3u8", NULL, 0, url, sizeof url)
        && !vcache_open("https://example.com/a.mpd", NULL, 0, url, sizeof url)
        && !vcache_open("https://example.com/a.mkv", NULL, 0, tiny, sizeof tiny));

  CHECK("vcache_open returns loopback URL with filename",
        vcache_open("https://cdn.example.com/path/Movie.2026.1080p.mkv?tok=abc", NULL, 0, url, sizeof url)
        && strstr(url, "/Movie.2026.1080p.mkv") != NULL);

  /* Verify cache directory has ZERO visible temp files (immediately unlinked!) */
  {
    char dpath[1024]; cache_dir(dpath, sizeof dpath);
    DIR *d = opendir(dpath);
    int entries = 0;
    if (d) { struct dirent *e; while ((e = readdir(d))) if (e->d_name[0] != '.') entries++; closedir(d); }
    CHECK("temp cache file is unlinked immediately on open (crash-proof!)", entries == 0);
  }

  /* HEAD + tail probe + 6-part multipart WHILE stream_worker fills */
  HttpResp r;
  CHECK("HEAD returns 200 with exact Content-Length",
        http_req(url, "HEAD", NULL, &r) && r.status == 200
        && strstr(r.hdr, "Content-Length: 16777216") != NULL
        && strstr(r.hdr, "Accept-Ranges: bytes") != NULL);
  free(r.body);

  CHECK("probe read at tail succeeds bit-for-bit without fragmenting cache",
        http_req(url, "GET", "bytes=16000000-16196607", &r) && r.status == 206
        && r.len == 196608 && verify_bytes(r.body, 16000000, r.len));
  free(r.body);
  CHECK("vcache_has_frac rejects NaN, out-of-range, and uncached tail",
        !vcache_has_frac(NAN) && !vcache_has_frac(-0.1) && !vcache_has_frac(1.1)
        && !vcache_has_frac(16000000.0 / (double)gFileSize));

  /* 6-part uncached multipart (> 4 parts -> 1 single upstream RTT passthrough!) */
  __atomic_store_n(&gMultiUpCalls, 0, __ATOMIC_RELEASE);
  CHECK("6-part uncached multipart uses 1-RTT upstream passthrough",
        http_req(url, "GET", "bytes=100000-116383, 3000000-3016383, 6000000-6016383, 9000000-9016383, 12000000-12016383, 15000000-15016383", &r)
        && r.status == 206 && strcasestr(r.hdr, "multipart/byteranges") != NULL
        && memmem(r.body, r.len, "bytes 100000-116383/16777216", 28) != NULL
        && memmem(r.body, r.len, "bytes 15000000-15016383/16777216", 32) != NULL
        && __atomic_load_n(&gMultiUpCalls, __ATOMIC_ACQUIRE) == 1);
  free(r.body);

  /* Wait for producer to reach 100% */
  VcacheStats st;
  for (int i = 0; i < 160; i++) {
    if (vcache_stats(&st) && st.complete) break;
    usleep(50000);
  }
  CHECK("stream_worker cached 100% uninterrupted in 1 single producer call",
        vcache_stats(&st) && st.complete && st.cached == gFileSize && __atomic_load_n(&gProdCalls, __ATOMIC_ACQUIRE) == 1);
  CHECK("vcache_has_frac returns 1 once cached", vcache_has_frac(0.5) && vcache_has_frac(0.99));

  /* Cached multipart + full GET + 5 sequential keep-alive probes: ZERO upstream calls */
  int callsBefore = __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE);
  CHECK("6-part multipart from 100% cache makes 0 network calls",
        http_req(url, "GET", "bytes=100000-116383, 3000000-3016383, 6000000-6016383, 9000000-9016383, 12000000-12016383, 15000000-15016383", &r)
        && r.status == 206 && strcasestr(r.hdr, "multipart/byteranges") != NULL
        && __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE) == callsBefore);
  free(r.body);

  CHECK("overlapping multipart ranges coalesce into 1 multipart part",
        http_req(url, "GET", "bytes=1000-2999, 2000-3999", &r) && r.status == 206
        && strcasestr(r.hdr, "multipart/byteranges") != NULL
        && memmem(r.body, r.len, "bytes 1000-3999/16777216", 24) != NULL);
  free(r.body);

  CHECK("full GET from 100% cache matches bit-for-bit with 0 network calls",
        http_req(url, "GET", NULL, &r) && r.status == 200
        && r.len == (size_t)gFileSize && verify_bytes(r.body, 0, r.len)
        && __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE) == callsBefore);
  free(r.body);

  /* Persistent HTTP/1.1 keep-alive probe socket */
  {
    int port = 0; char path[256] = "";
    parse_url_port_path(url, &port, path, sizeof path);
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)port);
    int kaOk = sfd >= 0 && connect(sfd, (struct sockaddr *)&a, sizeof a) == 0;
    for (int q = 0; q < 5 && kaOk; q++) {
      long long off = (long long)q * 1000000LL;
      char req[512];
      int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-%lld\r\nConnection: keep-alive\r\n\r\n", path, off, off + 511);
      kaOk = send_all(sfd, req, (size_t)rl);
      unsigned char rb[2048]; size_t got = 0; unsigned char *sep = NULL;
      while (kaOk && got < sizeof rb - 1) {
        ssize_t k = recv(sfd, rb + got, sizeof rb - 1 - got, 0);
        if (k <= 0) { kaOk = 0; break; }
        got += (size_t)k;
        rb[got] = 0;
        if (!sep) sep = memmem(rb, got, "\r\n\r\n", 4);
        if (sep && got >= (size_t)(sep + 4 - rb) + 512) break;
      }
      if (kaOk && sep) {
        *sep = 0;
        kaOk = strcasestr((char *)rb, "keep-alive") != NULL && verify_bytes(sep + 4, off, 512);
      }
    }
    if (sfd >= 0) close(sfd);
    CHECK("5 sequential HTTP/1.1 keep-alive probes reuse ONE loopback socket",
          kaOk && __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE) == callsBefore);
  }

  /* ---- 3. Adversarial HTTP & RFC 7233 breaker tests ---- */
  {
    int port = 0; char path[256] = "";
    parse_url_port_path(url, &port, path, sizeof path);

    /* Pipelined Request 2 Range must NOT bleed into Request 1 */
    char pipeReq[512];
    int pl = snprintf(pipeReq, sizeof pipeReq,
      "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\nGET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=100-199\r\n\r\n",
      path, path);
    CHECK("pipelined request 2 Range does NOT smuggle into request 1",
          http_raw(port, pipeReq, (size_t)pl, &r) && r.status == 200 && r.len == (size_t)gFileSize);
    free(r.body);

    /* Embedded NUL -> 400 Bad Request */
    char nulReq[64];
    int nl = snprintf(nulReq, sizeof nulReq, "GET %s HTTP/1.1\r\nX-A: ", path);
    nulReq[nl++] = '\0';
    memcpy(nulReq + nl, "\r\n\r\n", 4); nl += 4;
    CHECK("embedded NUL in headers returns 400", http_raw(port, nulReq, (size_t)nl, &r) && r.status == 400);
    free(r.body);

    /* Oversized headers >= 4096 B -> 431 */
    char bigReq[4200];
    int bl = snprintf(bigReq, sizeof bigReq, "GET %s HTTP/1.1\r\nX-Pad: ", path);
    memset(bigReq + bl, 'A', 4150 - (size_t)bl);
    memcpy(bigReq + 4150, "\r\n\r\n", 4);
    CHECK("oversized headers >= 4096 B return 431", http_raw(port, bigReq, 4154, &r) && r.status == 431);
    free(r.body);

    /* Malformed route IDs -> 404 */
    const char *badRoute = "GET /v/-1 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    CHECK("route /v/-1 returns 404", http_raw(port, badRoute, strlen(badRoute), &r) && r.status == 404);
    free(r.body);
    const char *junkRoute = "GET /v/1junk HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    CHECK("route /v/1junk returns 404", http_raw(port, junkRoute, strlen(junkRoute), &r) && r.status == 404);
    free(r.body);

    /* HTTP/1.0 with "HTTP/1.1" in User-Agent & Connection:close (no space) */
    char uaReq[256];
    int ul = snprintf(uaReq, sizeof uaReq, "HEAD %s HTTP/1.0\r\nUser-Agent: FakeHTTP/1.1\r\n\r\n", path);
    CHECK("HTTP/1.0 with HTTP/1.1 in User-Agent returns Connection: close",
          http_raw(port, uaReq, (size_t)ul, &r) && r.status == 200 && strcasestr(r.hdr, "Connection: close") != NULL);
    free(r.body);
    ul = snprintf(uaReq, sizeof uaReq, "HEAD %s HTTP/1.1\r\nConnection: keep-alive, close\r\n\r\n", path);
    CHECK("Connection: keep-alive, close returns Connection: close",
          http_raw(port, uaReq, (size_t)ul, &r) && r.status == 200 && strcasestr(r.hdr, "Connection: close") != NULL);
    free(r.body);
  }

  /* RFC 7233 edge cases */
  CHECK("suffix range bytes=-500",
        http_req(url, "GET", "bytes=-500", &r) && r.status == 206
        && r.len == 500 && verify_bytes(r.body, gFileSize - 500, 500));
  free(r.body);
  CHECK("bytes=-0 returns 416 (NOT 200 full file!)",
        http_req(url, "GET", "bytes=-0", &r) && r.status == 416);
  free(r.body);
  CHECK("malformed bytes=10-abc ignored -> 200 OK full file",
        http_req(url, "GET", "bytes=10-abc", &r) && r.status == 200 && r.len == (size_t)gFileSize);
  free(r.body);
  CHECK("out-of-range returns 416 with Content-Range */size",
        http_req(url, "GET", "bytes=16777216-", &r) && r.status == 416
        && strstr(r.hdr, "Content-Range: bytes */16777216") != NULL);
  free(r.body);
  CHECK("POST returns 405", http_req(url, "POST", NULL, &r) && r.status == 405);
  free(r.body);

  vcache_close();
  wait_all_pipes_freed();
  CHECK("vcache_close frees all NetPipes",
        __atomic_load_n(&gPipesAlloc, __ATOMIC_ACQUIRE) == __atomic_load_n(&gPipesFreed, __ATOMIC_ACQUIRE));
  CHECK("closed session returns 404", http_req(url, "GET", "bytes=0-9", &r) && r.status == 404);
  free(r.body);
}

/* ---- 4. upstream error propagation, corruption defense, non-Range disconnect, mobile 200 OK ---- */
static void test_upstream_protocol_edge_cases(void) {
  char url[512];
  HttpResp r;

  /* (a) Transient 503 text/html on attempt 1 MUST retry and succeed on attempt 2! */
  reset_mocks();
  __atomic_store_n(&gMockFailFirstN, 1, __ATOMIC_RELEASE);
  CHECK("open with transient 503 text/html on attempt 1",
        vcache_open("https://cdn.example.com/retry.mkv", NULL, 0, url, sizeof url));
  CHECK("transient 503 text/html retried and succeeded on attempt 2",
        http_req(url, "HEAD", NULL, &r) && r.status == 200
        && strstr(r.hdr, "Content-Length: 16777216") != NULL);
  free(r.body);
  vcache_close();

  /* (b) Deferred 206 headers: uncached probe hitting 429 returns exact 429 (NOT truncated 206!)
         AND probe_hdr rejects wrong-offset 206!
         AND non-multipart upstream returns 501 for >4-part batch! */
  reset_mocks();
  __atomic_store_n(&gChunkDelayUs, 500, __ATOMIC_RELEASE);
  CHECK("open for probe error / corruption defense",
        vcache_open("https://cdn.example.com/probe_err.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats st; if (vcache_stats(&st) && st.size > 0) break; usleep(10000); }

  __atomic_store_n(&gMockStatus, 429, __ATOMIC_RELEASE);
  CHECK("uncached probe hitting 429 returns exact HTTP 429 (not 206)",
        http_req(url, "GET", "bytes=14000000-14065535", &r) && r.status == 429 && r.len == 0);
  free(r.body);

  __atomic_store_n(&gMockStatus, 206, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockWrongCR, 1, __ATOMIC_RELEASE);
  CHECK("probe_hdr rejects mismatched Content-Range offset (returns 502, never corrupted bytes)",
        http_req(url, "GET", "bytes=14000000-14065535", &r) && r.status == 502 && r.len == 0);
  free(r.body);
  __atomic_store_n(&gMockWrongCR, 0, __ATOMIC_RELEASE);

  /* Non-multipart upstream returns 501 cleanly for >4 uncached parts */
  __atomic_store_n(&gMockMultiOk, 0, __ATOMIC_RELEASE);
  CHECK("non-multipart upstream returns 501 for 6 uncached parts (clean NR_NORANGE)",
        http_req(url, "GET", "bytes=10000000-10001023, 11000000-11001023, 12000000-12001023, 13000000-13001023, 14000000-14001023, 15000000-15001023", &r)
        && r.status == 501 && r.len == 0);
  free(r.body);

  /* prod_hdr must NOT mutate s->size when upstream returns 200 OK Content-Length: 42 on a non-zero seek! */
  __atomic_store_n(&gMockForce200OnNonZero, 1, __ATOMIC_RELEASE);
  CHECK("non-zero seek returning 200 OK CL=42 does NOT corrupt s->size",
        http_req(url, "HEAD", NULL, &r) && r.status == 200 && strstr(r.hdr, "Content-Length: 16777216") != NULL);
  free(r.body);
  vcache_close();

  /* (c) Non-Range server (200 OK) partial disconnect MUST NOT hang playback! */
  reset_mocks();
  __atomic_store_n(&gMockStatus, 200, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockDropAfter, 2 * (int)VC_MB, __ATOMIC_RELEASE);
  CHECK("open non-Range server that disconnects after 2 MB",
        vcache_open("https://cdn.example.com/norange.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats st; if (vcache_stats(&st) && st.cached >= 2 * VC_MB) break; usleep(20000); }
  CHECK("HEAD on non-Range server advertises Accept-Ranges: none",
        http_req(url, "HEAD", NULL, &r) && r.status == 200 && strstr(r.hdr, "Accept-Ranges: none") != NULL);
  free(r.body);
  /* Reading full file gets the 2 MB cached then exits cleanly (no hang!) */
  CHECK("main playback exits cleanly after non-Range partial disconnect (no infinite hang!)",
        http_req(url, "GET", NULL, &r) && r.status == 200 && r.len == (size_t)(2 * VC_MB));
  free(r.body);
  vcache_close();

  /* (d) Non-Range (200 OK) server on metered mobile data fails init fast (502 -> clean direct fallback, no 8 MB guillotine!) */
  reset_mocks();
  __atomic_store_n(&gFileSize, 32LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockStatus, 200, __ATOMIC_RELEASE);
  __atomic_store_n(&gWifi, 0, __ATOMIC_RELEASE);
  vcache_on_network_change(1, 0);
  gVcMobile = 0;
  CHECK("open 200 OK server on mobile data",
        vcache_open("https://cdn.example.com/mobile200.mkv", NULL, 0, url, sizeof url));
  CHECK("non-Range 200 OK server on mobile data fails init cleanly with 502 fallback",
        http_req(url, "GET", NULL, &r) && r.status == 502);
  free(r.body);
  vcache_close();

  /* (e) Mobile-data normal 206 + live toggle videoCacheMobile=1 resumes to 100% */
  reset_mocks();
  __atomic_store_n(&gFileSize, 32LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gWifi, 0, __ATOMIC_RELEASE);
  vcache_on_network_change(1, 0);
  gVcMobile = 0;
  CHECK("open 206 server on mobile data",
        vcache_open("https://cdn.example.com/mobile206.mkv", NULL, 0, url, sizeof url));
  VcacheStats st;
  for (int i = 0; i < 60; i++) {
    if (vcache_stats(&st) && st.pausedMobile) break;
    usleep(20000);
  }
  CHECK("mobile data pauses after 16 MB step with pausedMobile == 1",
        vcache_stats(&st) && st.pausedMobile == 1 && st.cached == VC_MOBILE_STEP && !st.complete);
  gVcMobile = 1;
  vcache_settings_changed();
  for (int i = 0; i < 80; i++) {
    if (vcache_stats(&st) && st.complete) break;
    usleep(30000);
  }
  CHECK("enabling videoCacheMobile resumes fill to 100%",
        vcache_stats(&st) && st.complete && st.cached == gFileSize);
  vcache_close();

  /* (f) Turning videoCache OFF mid-stream aborts download immediately and serves passthrough */
  reset_mocks();
  __atomic_store_n(&gChunkDelayUs, 400, __ATOMIC_RELEASE);
  CHECK("open for live videoCache=off toggle test",
        vcache_open("https://cdn.example.com/turnoff.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { if (vcache_stats(&st) && st.size > 0) break; usleep(15000); }
  snprintf(gVcMode, sizeof gVcMode, "off");
  vcache_settings_changed();
  usleep(100000);
  long long cachedAfterOff = vcache_stats(&st) ? st.cached : -1;
  usleep(150000);
  CHECK("turning videoCache off stops background download promptly",
        vcache_stats(&st) && st.cached == cachedAfterOff && st.cached < gFileSize);
  CHECK("uncached main seek after videoCache=off still plays cleanly via passthrough",
        http_req(url, "GET", "bytes=12582912-", &r) && r.status == 206
        && r.len == (size_t)(gFileSize - 12582912) && verify_bytes(r.body, 12582912, r.len));
  free(r.body);
  vcache_close();

  /* (g) HLS & DASH disguised content-types fail fast with 502 */
  reset_mocks();
  snprintf(gMockCtype, sizeof gMockCtype, "application/vnd.apple.mpegurl");
  CHECK("open HLS-disguised URL", vcache_open("https://cdn.example.com/stream/playlist", NULL, 0, url, sizeof url));
  CHECK("HLS content-type returns 502 fast", http_req(url, "GET", NULL, &r) && r.status == 502);
  free(r.body);
  vcache_close();
}

/* ---- 5. Seek pivot + anti-ping-pong + concurrent eviction TOCTOU stress test ---- */
typedef struct {
  char url[512];
  int  stop;
  int  corrupt;
  int  reads;
} StressArg;

static void *evict_reader_thread(void *arg) {
  StressArg *sa = arg;
  unsigned seed = (unsigned)(uintptr_t)pthread_self() ^ 0x9e3779b9u;
  while (!__atomic_load_n(&sa->stop, __ATOMIC_ACQUIRE)) {
    seed = seed * 1664525u + 1013904223u;
    long long off = (long long)(seed % (unsigned)(23 * VC_MB));
    long long len = 65536;
    char rg[64];
    snprintf(rg, sizeof rg, "bytes=%lld-%lld", off, off + len - 1);
    HttpResp r;
    if (http_req(sa->url, "GET", rg, &r)) {
      if (r.status == 206 && r.len == (size_t)len) {
        if (!verify_bytes(r.body, off, r.len))
          __atomic_add_fetch(&sa->corrupt, 1, __ATOMIC_RELAXED);
        else
          __atomic_add_fetch(&sa->reads, 1, __ATOMIC_RELAXED);
      }
      free(r.body);
    }
  }
  return NULL;
}

static void test_eviction_toctou_and_pivot_stress(void) {
  /* (a) Seek pivot & wrap to 100% */
  reset_mocks();
  __atomic_store_n(&gChunkDelayUs, 200, __ATOMIC_RELEASE);
  char url[512];
  CHECK("open for seek-pivot test", vcache_open("https://cdn.example.com/film.mp4", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats st; if (vcache_stats(&st) && st.size > 0) break; usleep(20000); }
  HttpResp r;
  CHECK("uncached main seek pivots producer and streams exact bytes [11 MB, 16 MB)",
        http_req(url, "GET", "bytes=11534336-", &r) && r.status == 206
        && r.len == (size_t)(gFileSize - 11534336) && verify_bytes(r.body, 11534336, r.len));
  free(r.body);
  VcacheStats st;
  for (int i = 0; i < 100; i++) { if (vcache_stats(&st) && st.complete) break; usleep(50000); }
  CHECK("after seek pivot, producer wraps and caches 100%",
        vcache_stats(&st) && st.complete && st.cached == gFileSize);
  vcache_close();

  /* (b) Concurrent live eviction + 4 parallel readers hammering random offsets (TOCTOU corruption stress!) */
  reset_mocks();
  __atomic_store_n(&gFileSize, 24LL * VC_MB, __ATOMIC_RELEASE);
  snprintf(gMockCtype, sizeof gMockCtype, "video/mp4");
  CHECK("open for live sliding-window eviction + TOCTOU stress test",
        vcache_open("https://cdn.example.com/remux.mp4", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { if (vcache_stats(&st) && st.size > 0) break; usleep(10000); }
  int canP = 0;
  pthread_mutex_lock(&gMu);
  if (gCur) {
    pthread_mutex_lock(&gCur->mu);
    gCur->budget = 14LL * VC_MB;
    canP = gCur->canPunch;
    pthread_cond_broadcast(&gCur->cv);
    pthread_mutex_unlock(&gCur->mu);
  }
  pthread_mutex_unlock(&gMu);

  if (canP) {
    StressArg sa;
    memset(&sa, 0, sizeof sa);
    snprintf(sa.url, sizeof sa.url, "%s", url);
    pthread_t th[4];
    int started = 0;
    for (int i = 0; i < 4; i++) {
      if (pthread_create(&th[i], NULL, evict_reader_thread, &sa) == 0) started++;
    }
    /* Hammer forward and backward seeks across the 24 MB file while budget is 14 MB (forces repeated punch_hole!) */
    long long seeks[4] = { 18 * VC_MB, 5 * VC_MB, 17 * VC_MB, 6 * VC_MB };
    int seekOk = 1;
    for (int q = 0; q < 4; q++) {
      char rg[64];
      snprintf(rg, sizeof rg, "bytes=%lld-", seeks[q]);
      if (!http_req(url, "GET", rg, &r) || r.status != 206
          || r.len != (size_t)(24 * VC_MB - seeks[q])
          || !verify_bytes(r.body, seeks[q], r.len)) seekOk = 0;
      free(r.body);
    }
    __atomic_store_n(&sa.stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);

    CHECK("repeated forward/backward eviction seeks deliver exact bytes", seekOk);
    CHECK("4 concurrent readers during live hole-punch eviction saw ZERO corrupted/zeroed bytes",
          __atomic_load_n(&sa.corrupt, __ATOMIC_ACQUIRE) == 0 && __atomic_load_n(&sa.reads, __ATOMIC_ACQUIRE) > 0);
    CHECK("head [0, 4 MB) preserved after eviction stress",
          http_req(url, "GET", "bytes=0-65535", &r) && r.status == 206
          && r.len == 65536 && verify_bytes(r.body, 0, 65536));
    free(r.body);
  }
  vcache_close();

  /* (c) Rapid back-to-back vcache_open/vcache_close churn */
  reset_mocks();
  int churnOk = 1;
  for (int i = 0; i < 10; i++) {
    if (!vcache_open("https://cdn.example.com/churn.mkv", NULL, 0, url, sizeof url)) churnOk = 0;
    usleep(15000);
    vcache_close();
  }
  CHECK("10x rapid vcache_open/vcache_close churn completes cleanly", churnOk);
}

/* ---- helpers for streaming / latency benchmarks ---- */
static int connect_loopback(int port, int rcvBuf) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (rcvBuf > 0) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof rcvBuf);
  struct timeval tv = { 10, 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((unsigned short)port);
  if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
  return fd;
}

static int read_http_headers(int fd, char *hdrOut, size_t hdrCap, int *statusOut, unsigned char *leftBuf, size_t leftCap, size_t *leftLen) {
  size_t tot = 0;
  char raw[4096];
  unsigned char *sep = NULL;
  while (tot < sizeof raw - 1) {
    ssize_t k = recv(fd, raw + tot, sizeof raw - 1 - tot, 0);
    if (k <= 0) { if (k < 0 && errno == EINTR) continue; return 0; }
    tot += (size_t)k;
    raw[tot] = 0;
    sep = memmem(raw, tot, "\r\n\r\n", 4);
    if (sep) break;
  }
  if (!sep) return 0;
  size_t hl = (size_t)((char *)sep - raw);
  if (hl >= hdrCap) hl = hdrCap - 1;
  memcpy(hdrOut, raw, hl);
  hdrOut[hl] = 0;
  *statusOut = 0;
  sscanf(hdrOut, "HTTP/%*s %d", statusOut);
  size_t rem = tot - (size_t)((char *)sep + 4 - raw);
  if (rem > leftCap) rem = leftCap;
  if (rem > 0) memcpy(leftBuf, sep + 4, rem);
  *leftLen = rem;
  return 1;
}

static int cmp_dbl(const void *a, const void *b) {
  double da = *(const double *)a, db = *(const double *)b;
  return da < db ? -1 : da > db ? 1 : 0;
}

/* ---- T1: Paused/slow consumer backpressure (cached + passthrough) & fast close teardown ---- */
static void test_t1_pause_backpressure_and_teardown(void) {
  char url[512];
  int port = 0; char path[256] = "";

  /* (a) Cached playback with 2.2 s mid-stream consumer pause */
  reset_mocks();
  __atomic_store_n(&gFileSize, 12LL * VC_MB, __ATOMIC_RELEASE);
  CHECK("T1a: open for cached pause-backpressure test",
        vcache_open("https://cdn.example.com/t1a.mkv", NULL, 0, url, sizeof url));
  parse_url_port_path(url, &port, path, sizeof path);
  {
    int fd = connect_loopback(port, 32768);
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-\r\nConnection: close\r\n\r\n", path);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long pos = 0;
    if (ok && ll > 0) { ok = verify_bytes(left, 0, ll); pos += (long long)ll; }
    int pausedOnce = 0;
    while (ok && pos < 12LL * VC_MB) {
      if (!pausedOnce && pos >= 2 * VC_MB) { pausedOnce = 1; usleep(2200000); } /* simulate 2.2 s user pause with full TCP send buf */
      ssize_t k = recv(fd, buf, sizeof buf, 0);
      if (k <= 0) { if (k < 0 && errno == EINTR) continue; ok = 0; break; }
      if (!verify_bytes(buf, pos, (size_t)k)) { ok = 0; break; }
      pos += (long long)k;
    }
    if (fd >= 0) close(fd);
    CHECK("T1a: cached stream survives 2.2 s pause and delivers all 12 MB bit-exact", ok && pos == 12LL * VC_MB);
  }
  vcache_close();

  /* (b) Passthrough (videoCache=off mid-stream) survives 2.2 s consumer pause! */
  reset_mocks();
  __atomic_store_n(&gFileSize, 12LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 300, __ATOMIC_RELEASE);
  CHECK("T1b: open for passthrough pause test",
        vcache_open("https://cdn.example.com/t1b.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size > 0) break; usleep(15000); }
  snprintf(gVcMode, sizeof gVcMode, "off");
  vcache_settings_changed();
  usleep(80000);
  parse_url_port_path(url, &port, path, sizeof path);
  {
    int fd = connect_loopback(port, 32768);
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    long long startOff = 4 * VC_MB;
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, startOff);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long pos = startOff;
    if (ok && ll > 0) { ok = verify_bytes(left, pos, ll); pos += (long long)ll; }
    int pausedOnce = 0;
    while (ok && pos < 12LL * VC_MB) {
      if (!pausedOnce && pos >= 6 * VC_MB) { pausedOnce = 1; usleep(2200000); }
      ssize_t k = recv(fd, buf, sizeof buf, 0);
      if (k <= 0) { if (k < 0 && errno == EINTR) continue; ok = 0; break; }
      if (!verify_bytes(buf, pos, (size_t)k)) { ok = 0; break; }
      pos += (long long)k;
    }
    if (fd >= 0) close(fd);
    CHECK("T1b: passthrough playback survives 2.2 s pause and delivers 8 MB bit-exact", ok && pos == 12LL * VC_MB);
  }
  vcache_close();

  /* (c) vcache_close() while slow consumer is completely blocked in send() finishes < 500 ms */
  reset_mocks();
  __atomic_store_n(&gFileSize, 16LL * VC_MB, __ATOMIC_RELEASE);
  CHECK("T1c: open for blocked-consumer teardown test",
        vcache_open("https://cdn.example.com/t1c.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 60; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.complete) break; usleep(20000); }
  parse_url_port_path(url, &port, path, sizeof path);
  {
    int fd = connect_loopback(port, 16384);
    char req[512];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-\r\nConnection: close\r\n\r\n", path);
    send_all(fd, req, (size_t)rl);
    usleep(120000); /* server fills kernel send buffer and blocks in send_all_ex */
    double t0 = mono_s();
    vcache_close();
    double closeMs = (mono_s() - t0) * 1000.0;
    for (int i = 0; i < 40 && __atomic_load_n(&gClients, __ATOMIC_ACQUIRE) > 0; i++) usleep(25000);
    double drainMs = (mono_s() - t0) * 1000.0;
    if (fd >= 0) close(fd);
    CHECK("T1c: vcache_close() returns < 500 ms and blocked client_thread exits <= 600 ms",
          closeMs < 500.0 && drainMs < 600.0 && __atomic_load_n(&gClients, __ATOMIC_ACQUIRE) == 0);
  }
}

/* ---- T2: Sliding-window rolling eviction across 64 MB / 24 MB budget (0 thrash, 0 micro-Range storm) ---- */
static void test_t2_sliding_window_rolling_eviction_no_thrash(void) {
  reset_mocks();
  long long fsz = 64LL * VC_MB;
  __atomic_store_n(&gFileSize, fsz, __ATOMIC_RELEASE);
  gTestBudgetMb = 24; /* real sliding-window 24 MB budget right from vcache_open() */
  char url[512];
  CHECK("T2: open 64 MB file for sliding-window eviction test",
        vcache_open("https://cdn.example.com/t2_rolling.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size == fsz) break; usleep(15000); }

  int canP = 0;
  pthread_mutex_lock(&gMu);
  if (gCur) {
    pthread_mutex_lock(&gCur->mu);
    canP = gCur->canPunch;
    pthread_mutex_unlock(&gCur->mu);
  }
  pthread_mutex_unlock(&gMu);

  if (canP) {
    int port = 0; char path[256] = "";
    parse_url_port_path(url, &port, path, sizeof path);
    int fd = connect_loopback(port, 262144);
    char req[512], hdr[2048]; unsigned char left[4096], buf[131072];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-\r\nConnection: close\r\n\r\n", path);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long pos = 0, maxCached = 0;
    double maxGapMs = 0, lastAt = mono_s();
    if (ok && ll > 0) { ok = verify_bytes(left, 0, ll); pos += (long long)ll; }
    while (ok && pos < fsz) {
      ssize_t k = recv(fd, buf, sizeof buf, 0);
      if (k <= 0) { if (k < 0 && errno == EINTR) continue; ok = 0; break; }
      double now = mono_s();
      double gap = (now - lastAt) * 1000.0;
      if (gap > maxGapMs) maxGapMs = gap;
      lastAt = now;
      if (!verify_bytes(buf, pos, (size_t)k)) { ok = 0; break; }
      pos += (long long)k;
      if ((pos & ((2 * VC_MB) - 1)) == 0) {
        VcacheStats vs;
        if (vcache_stats(&vs) && vs.cached > maxCached) maxCached = vs.cached;
        usleep(12000); /* pace slightly so producer runs sliding-window evictions */
      }
    }
    if (fd >= 0) close(fd);
    long long upBytes = __atomic_load_n(&gUpstreamBytes, __ATOMIC_ACQUIRE);
    int tinyR = __atomic_load_n(&gTinyRangeCalls, __ATOMIC_ACQUIRE);
    printf("     T2 metrics: upBytes=%.1f MB / %.1f MB (%.2fx), maxCached=%.1f MB, maxGap=%.1f ms, tinyRanges=%d\n",
           upBytes / (double)VC_MB, fsz / (double)VC_MB, (double)upBytes / (double)fsz,
           maxCached / (double)VC_MB, maxGapMs, tinyR);
    CHECK("T2: continuous 64 MB playback over 24 MB budget is 100% bit-exact", ok && pos == fsz);
    CHECK("T2: ZERO forward-eviction thrash (upstream <= 1.25x file size) & 0 micro-Range storm",
          upBytes <= (long long)(fsz * 1.25) && tinyR <= 2);
    CHECK("T2: storage stayed bounded near 24 MB budget & max delivery gap < 300 ms",
          maxCached <= 30LL * VC_MB && maxGapMs < 300.0);
    /* Verify head & tail preserved on disk with 0 extra network calls */
    int callsBefore = __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE);
    HttpResp r;
    CHECK("T2: head [0, 64 KB) preserved on disk after rolling eviction",
          http_req(url, "GET", "bytes=0-65535", &r) && r.status == 206 && r.len == 65536
          && verify_bytes(r.body, 0, 65536) && __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE) == callsBefore);
    free(r.body);
    CHECK("T2: tail [63 MB, 63 MB + 64 KB) preserved on disk after rolling eviction",
          http_req(url, "GET", "bytes=66060288-66125823", &r) && r.status == 206 && r.len == 65536
          && verify_bytes(r.body, 66060288, 65536) && __atomic_load_n(&gPipeCalls, __ATOMIC_ACQUIRE) == callsBefore);
    free(r.body);
  }
  vcache_close();
}

/* ---- T3: Overlapping stale Conn 1 + active Conn 2 (leadCid) & open-ended EOF tail probe ---- */
static void test_t3_overlapping_conns_and_eof_tail_probe(void) {
  char url[512];
  int port = 0; char path[256] = "";

  /* (a) Open-ended EOF tail probe MUST NOT abort/pivot stream_worker! */
  reset_mocks();
  __atomic_store_n(&gFileSize, 16LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 400, __ATOMIC_RELEASE);
  CHECK("T3a: open for open-ended EOF tail probe test",
        vcache_open("https://cdn.example.com/t3_tail.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size == 16LL * VC_MB) break; usleep(15000); }
  HttpResp r;
  /* Last 1 MB open-ended request (just like libVLC reading MKV Cues / MP4 moov at EOF!) */
  CHECK("T3a: open-ended EOF tail probe [15 MB, 16 MB) succeeds bit-exact",
        http_req(url, "GET", "bytes=15728640-", &r) && r.status == 206
        && r.len == (size_t)VC_MB && verify_bytes(r.body, 15728640, r.len));
  free(r.body);
  for (int i = 0; i < 160; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.complete) break; usleep(30000); }
  CHECK("T3a: open-ended EOF tail probe did NOT interrupt stream_worker (gProdCalls == 1)",
        __atomic_load_n(&gProdCalls, __ATOMIC_ACQUIRE) == 1);
  vcache_close();

  /* (b) Stale Conn 1 + active Conn 2 overlap: Conn 1 must NOT clobber Conn 2's playPos/wantPos */
  reset_mocks();
  __atomic_store_n(&gFileSize, 16LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 300, __ATOMIC_RELEASE);
  CHECK("T3b: open for overlapping stale-connection leadCid test",
        vcache_open("https://cdn.example.com/t3_lead.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.cached >= VC_MB) break; usleep(15000); }
  parse_url_port_path(url, &port, path, sizeof path);
  {
    int fd1 = connect_loopback(port, 65536);
    int fd2 = -1;
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    int st = 0; size_t ll = 0;
    int rl1 = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-\r\nConnection: close\r\n\r\n", path);
    int ok1 = fd1 >= 0 && send_all(fd1, req, (size_t)rl1) && read_http_headers(fd1, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    usleep(40000);

    /* Conn 2 opens at 10 MB while Conn 1 is STILL open! */
    fd2 = connect_loopback(port, 65536);
    long long off2 = 10 * VC_MB;
    int rl2 = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, off2);
    int st2 = 0; size_t ll2 = 0;
    int ok2 = fd2 >= 0 && send_all(fd2, req, (size_t)rl2) && read_http_headers(fd2, hdr, sizeof hdr, &st2, left, sizeof left, &ll2) && st2 == 206;

    /* Read 512 KB from Conn 2, meanwhile read 128 KB from stale Conn 1 */
    long long got2 = (long long)ll2;
    if (ok2 && ll2 > 0) ok2 = verify_bytes(left, off2, ll2);
    while (ok2 && got2 < 512 * 1024) {
      ssize_t k = recv(fd2, buf, sizeof buf, 0);
      if (k <= 0) { ok2 = 0; break; }
      if (!verify_bytes(buf, off2 + got2, (size_t)k)) { ok2 = 0; break; }
      got2 += (long long)k;
    }
    /* Stale Conn 1 reads one chunk while Conn 2 is active */
    if (ok1) (void)recv(fd1, buf, sizeof buf, 0);

    long long playPosNow = -1;
    pthread_mutex_lock(&gMu);
    if (gCur) { pthread_mutex_lock(&gCur->mu); playPosNow = gCur->playPos; pthread_mutex_unlock(&gCur->mu); }
    pthread_mutex_unlock(&gMu);

    if (fd1 >= 0) close(fd1);
    if (fd2 >= 0) close(fd2);
    CHECK("T3b: stale Conn 1 does NOT clobber active Conn 2 playPos (stays >= 10 MB)",
          ok1 && ok2 && playPosNow >= off2);
  }
  vcache_close();
}

/* ---- T4: Seekprev burst, Batch 1 nb=2 multiOk detection, truncated multipart, starvation 503 gate ---- */
typedef struct { char url[512]; char range[64]; int status; size_t len; } ProbeJob;
static void *probe_worker_fn(void *arg) {
  ProbeJob *j = arg;
  HttpResp r;
  if (http_req(j->url, "GET", j->range, &r)) { j->status = r.status; j->len = r.len; free(r.body); }
  return NULL;
}

static void test_t4_seekprev_burst_multipart_and_starvation_gate(void) {
  char url[512];
  HttpResp r;

  /* (a) Batch 1 (nb=2) non-multipart detection latches multiOk == 0 -> Batch 2 makes 0 upstream calls */
  reset_mocks();
  __atomic_store_n(&gChunkDelayUs, 500, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockMultiOk, 0, __ATOMIC_RELEASE);
  CHECK("T4a: open for Batch 1 nb=2 multipart detection test",
        vcache_open("https://cdn.example.com/t4_multi.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size > 0) break; usleep(15000); }
  __atomic_store_n(&gMultiUpCalls, 0, __ATOMIC_RELEASE);
  CHECK("T4a: 2-part uncached multipart on non-multipart upstream returns 501 on Batch 1",
        http_req(url, "GET", "bytes=10000000-10001023, 12000000-12001023", &r) && r.status == 501);
  free(r.body);
  int upAfter1 = __atomic_load_n(&gMultiUpCalls, __ATOMIC_ACQUIRE);
  CHECK("T4a: second 2-part multipart returns 501 immediately (latched multiOk=0, 0 extra upstream RTTs)",
        http_req(url, "GET", "bytes=11000000-11001023, 13000000-13001023", &r) && r.status == 501
        && __atomic_load_n(&gMultiUpCalls, __ATOMIC_ACQUIRE) == upAfter1);
  free(r.body);
  vcache_close();

  /* (b) Truncated upstream multipart on persistent keep-alive socket closes cleanly (no framing deadlock) */
  reset_mocks();
  __atomic_store_n(&gChunkDelayUs, 500, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockTruncMulti, 1, __ATOMIC_RELEASE);
  CHECK("T4b: open for truncated multipart keep-alive test",
        vcache_open("https://cdn.example.com/t4_trunc.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size > 0) break; usleep(15000); }
  {
    int port = 0; char path[256] = "";
    parse_url_port_path(url, &port, path, sizeof path);
    int fd = connect_loopback(port, 65536);
    char req[512];
    int rl = snprintf(req, sizeof req,
      "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=10000000-10004095, 11000000-11004095, 12000000-12004095, 13000000-13004095, 14000000-14004095\r\nConnection: keep-alive\r\n\r\n",
      path);
    double t0 = mono_s();
    send_all(fd, req, (size_t)rl);
    char buf[4096];
    ssize_t k;
    do { k = recv(fd, buf, sizeof buf, 0); } while (k > 0 || (k < 0 && errno == EINTR));
    double elapsed = (mono_s() - t0) * 1000.0;
    close(fd);
    CHECK("T4b: truncated multipart closes keep-alive socket cleanly in < 1 s (no framing deadlock)",
          k == 0 && elapsed < 1000.0);
  }
  vcache_close();

  /* (c) Upstream probe concurrency cap (<= VC_MAX_UP_PROBES) & waiter-starvation shedding (503) */
  reset_mocks();
  __atomic_store_n(&gFileSize, 32LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 500, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockProbeDelayMs, 150, __ATOMIC_RELEASE);
  CHECK("T4c: open for probe concurrency cap + starvation shedding test",
        vcache_open("https://cdn.example.com/t4_gate.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size == 32LL * VC_MB) break; usleep(15000); }
  {
    /* Launch 6 concurrent interior uncached probes (with no starving reader): peak active <= VC_MAX_UP_PROBES */
    ProbeJob jobs[6]; pthread_t th[6];
    for (int i = 0; i < 6; i++) {
      snprintf(jobs[i].url, sizeof jobs[i].url, "%s", url);
      long long off = (long long)(10 + i * 2) * VC_MB;
      snprintf(jobs[i].range, sizeof jobs[i].range, "bytes=%lld-%lld", off, off + 65535);
      jobs[i].status = 0; jobs[i].len = 0;
      pthread_create(&th[i], NULL, probe_worker_fn, &jobs[i]);
    }
    for (int i = 0; i < 6; i++) pthread_join(th[i], NULL);
    int peak = __atomic_load_n(&gPeakUpProbes, __ATOMIC_ACQUIRE);
    int okCnt = 0;
    for (int i = 0; i < 6; i++) if (jobs[i].status == 206 && jobs[i].len == 65536) okCnt++;
    CHECK("T4c: 6 concurrent uncached probes stay serialized <= VC_MAX_UP_PROBES (2) and all succeed",
          peak <= VC_MAX_UP_PROBES && okCnt == 6);

    /* Simulate active waiter starvation: interior background probe MUST shed with 503, small head probe still passes! */
    pthread_mutex_lock(&gMu);
    if (gCur) __atomic_add_fetch(&gCur->waiters, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&gMu);
    CHECK("T4c: interior uncached probe sheds with 503 while main playback is starving",
          http_req(url, "GET", "bytes=20971520-21037055", &r) && r.status == 503);
    free(r.body);
    CHECK("T4c: small metadata probe near head STILL succeeds during waiter starvation",
          http_req(url, "GET", "bytes=0-32767", &r) && r.status == 206 && r.len == 32768);
    free(r.body);
    pthread_mutex_lock(&gMu);
    if (gCur) __atomic_sub_fetch(&gCur->waiters, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&gMu);
  }
  vcache_close();
}

/* ---- T5: Mid-stream drops, REAL backoff timing (+ Retry-After), 5 s waiter-stall recycle, permanent 403 ---- */
static void test_t5_upstream_faults_real_backoff_and_stall_recycle(void) {
  char url[512];
  HttpResp r;

  /* (a) Mid-stream TCP drops recover automatically to 100% */
  reset_mocks();
  __atomic_store_n(&gFileSize, 8LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockDropAfter, 2 * (int)VC_MB, __ATOMIC_RELEASE);
  CHECK("T5a: open for repeated TCP drop recovery test",
        vcache_open("https://cdn.example.com/t5_drop.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 80; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.complete) break; usleep(25000); }
  CHECK("T5a: repeated 2 MB TCP drops recover seamlessly to 100% bit-exact",
        http_req(url, "GET", NULL, &r) && r.status == 200 && r.len == (size_t)(8LL * VC_MB) && verify_bytes(r.body, 0, r.len));
  free(r.body);
  vcache_close();

  /* (b) Transient 429 + Retry-After: 1 enforces REAL wall-clock backoff (NEVER < 1 ms storm!) even with waiting reader */
  reset_mocks();
  __atomic_store_n(&gFileSize, 8LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockDropAfter, 1 * (int)VC_MB, __ATOMIC_RELEASE); /* force second producer request */
  __atomic_store_n(&gMockFail429Count, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockRetryAfter, 1, __ATOMIC_RELEASE);
  CHECK("T5b: open for real-wall-clock 429 Retry-After backoff test",
        vcache_open("https://cdn.example.com/t5_429.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.cached >= VC_MB) break; usleep(15000); }
  __atomic_store_n(&gMockDropAfter, 0, __ATOMIC_RELEASE);
  double t0 = mono_s();
  CHECK("T5b: main reader waits through real Retry-After=1 s backoff (not <1 ms 502 storm!) and gets all 8 MB",
        http_req(url, "GET", "bytes=0-", &r) && r.status == 206 && r.len == (size_t)(8LL * VC_MB) && verify_bytes(r.body, 0, r.len));
  double elapsedMs = (mono_s() - t0) * 1000.0;
  free(r.body);
  CHECK("T5b: Retry-After=1 s actually slept >= 800 ms (no broken-backoff burst)", elapsedMs >= 800.0);
  vcache_close();

  /* (c) Permanent 403 mid-stream stops producer cleanly and unblocks waiting reader promptly */
  reset_mocks();
  __atomic_store_n(&gFileSize, 8LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockDropAfter, 1 * (int)VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockPerm403AfterInit, 1, __ATOMIC_RELEASE);
  CHECK("T5c: open for permanent 403 mid-stream test",
        vcache_open("https://cdn.example.com/t5_403.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.cached >= VC_MB) break; usleep(15000); }
  double t403 = mono_s();
  CHECK("T5c: permanent 403 stops producer and unblocks waiting reader with 502 in < 1.5 s",
        http_req(url, "GET", "bytes=4194304-", &r) && r.status == 502 && (mono_s() - t403) < 1.5);
  free(r.body);
  vcache_close();

  /* (d) 5 s silent upstream hang while reader waits -> waiter-stall recycle calls net_pipe_fresh() & recovers! */
  reset_mocks();
  __atomic_store_n(&gFileSize, 4LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockSilentStallAfter, 1 * (int)VC_MB, __ATOMIC_RELEASE);
  CHECK("T5d: open for 5 s silent upstream stall recycle test",
        vcache_open("https://cdn.example.com/t5_stall.mkv", NULL, 0, url, sizeof url));
  double ts0 = mono_s();
  CHECK("T5d: waiter-stall recycle forces fresh TCP socket after 5 s and delivers all 4 MB bit-exact",
        http_req(url, "GET", "bytes=0-", &r) && r.status == 206 && r.len == (size_t)(4LL * VC_MB)
        && verify_bytes(r.body, 0, r.len)
        && __atomic_load_n(&gPipeFreshCalls, __ATOMIC_ACQUIRE) >= 1
        && (mono_s() - ts0) >= 4.5 && (mono_s() - ts0) < 9.0);
  free(r.body);
  vcache_close();
}

/* ---- T6: Seek latency SLAs (cached p95, uncached p95, chase without pivot) ---- */
static void test_t6_seek_latency_slas(void) {
  reset_mocks();
  __atomic_store_n(&gFileSize, 24LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 250, __ATOMIC_RELEASE);
  char url[512];
  CHECK("T6: open 24 MB file for seek latency SLA benchmarks",
        vcache_open("https://cdn.example.com/t6_sla.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 120; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.cached >= 10 * VC_MB) break; usleep(20000); }

  /* 20 cached seeks -> measure TTFB (header + first 64 KB) */
  int port = 0; char path[256] = "";
  parse_url_port_path(url, &port, path, sizeof path);
  double cachedMs[20];
  int cachedOk = 1;
  for (int i = 0; i < 20; i++) {
    long long off = (long long)(i % 8) * VC_MB;
    double t0 = mono_s();
    int fd = connect_loopback(port, 65536);
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, off);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long got = (long long)ll;
    if (ok && ll > 0) ok = verify_bytes(left, off, ll);
    while (ok && got < 65536) {
      ssize_t k = recv(fd, buf, (size_t)(65536 - got), 0);
      if (k <= 0) { ok = 0; break; }
      if (!verify_bytes(buf, off + got, (size_t)k)) { ok = 0; break; }
      got += (long long)k;
    }
    cachedMs[i] = (mono_s() - t0) * 1000.0;
    if (fd >= 0) close(fd);
    if (!ok) cachedOk = 0;
  }
  qsort(cachedMs, 20, sizeof(double), cmp_dbl);
  printf("     T6 cached seek TTFB: p50=%.2f ms, p95=%.2f ms, max=%.2f ms\n", cachedMs[10], cachedMs[18], cachedMs[19]);
  CHECK("T6: 20 cached seeks during active fill have p95 TTFB < 15 ms", cachedOk && cachedMs[18] < 15.0);

  /* 6 uncached seeks -> measure TTFB */
  double uncachedMs[6];
  int uncachedOk = 1;
  __atomic_store_n(&gChunkDelayUs, 50, __ATOMIC_RELEASE);
  for (int i = 0; i < 6; i++) {
    long long off = (long long)(17 + i) * VC_MB;
    double t0 = mono_s();
    int fd = connect_loopback(port, 65536);
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, off);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long got = (long long)ll;
    if (ok && ll > 0) ok = verify_bytes(left, off, ll);
    while (ok && got < 32768) {
      ssize_t k = recv(fd, buf, (size_t)(32768 - got), 0);
      if (k <= 0) { ok = 0; break; }
      if (!verify_bytes(buf, off + got, (size_t)k)) { ok = 0; break; }
      got += (long long)k;
    }
    uncachedMs[i] = (mono_s() - t0) * 1000.0;
    if (fd >= 0) close(fd);
    if (!ok) uncachedOk = 0;
  }
  qsort(uncachedMs, 6, sizeof(double), cmp_dbl);
  printf("     T6 uncached seek TTFB: p50=%.2f ms, max=%.2f ms\n", uncachedMs[3], uncachedMs[5]);
  CHECK("T6: 6 uncached seeks have p50 TTFB < 80 ms and max < 200 ms", uncachedOk && uncachedMs[3] < 80.0 && uncachedMs[5] < 200.0);
  vcache_close();

  /* Chase within VC_CHASE_B (1 MB ahead of active producer) -> ZERO pivot! */
  reset_mocks();
  __atomic_store_n(&gFileSize, 16LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 600, __ATOMIC_RELEASE);
  CHECK("T6: open for chase-no-pivot test",
        vcache_open("https://cdn.example.com/t6_chase.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.cached >= VC_MB) break; usleep(15000); }
  VcacheStats vs0; vcache_stats(&vs0);
  long long chaseOff = vs0.cached + 512 * 1024;
  int prodBefore = __atomic_load_n(&gProdCalls, __ATOMIC_ACQUIRE);
  parse_url_port_path(url, &port, path, sizeof path);
  {
    int fd = connect_loopback(port, 65536);
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, chaseOff);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long got = (long long)ll;
    if (ok && ll > 0) ok = verify_bytes(left, chaseOff, ll);
    while (ok && got < 65536) {
      ssize_t k = recv(fd, buf, (size_t)(65536 - got), 0);
      if (k <= 0) { ok = 0; break; }
      if (!verify_bytes(buf, chaseOff + got, (size_t)k)) { ok = 0; break; }
      got += (long long)k;
    }
    if (fd >= 0) close(fd);
    CHECK("T6: forward seek 512 KB ahead chases producer with ZERO extra pivot",
          ok && __atomic_load_n(&gProdCalls, __ATOMIC_ACQUIRE) == prodBefore);
  }
  vcache_close();
}

/* ---- T7: Rapid 60-seek storm (40 aborted scrubs + 20 settled verifies) ---- */
static void test_t7_rapid_60_seek_storm(void) {
  reset_mocks();
  __atomic_store_n(&gFileSize, 32LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 150, __ATOMIC_RELEASE);
  char url[512];
  CHECK("T7: open 32 MB file for 60-seek storm",
        vcache_open("https://cdn.example.com/t7_storm.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size == 32LL * VC_MB) break; usleep(15000); }

  int port = 0; char path[256] = "";
  parse_url_port_path(url, &port, path, sizeof path);

  /* 40 rapid overlapping aborted scrubs */
  for (int i = 0; i < 40; i++) {
    int fd = connect_loopback(port, 32768);
    if (fd >= 0) {
      long long off = (long long)((i * 7 + 3) % 28) * VC_MB;
      char req[512];
      int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, off);
      send_all(fd, req, (size_t)rl);
      usleep(4000);
      close(fd);
    }
  }

  /* 20 settled seeks verifying 128 KB each */
  int settledOk = 1;
  for (int i = 0; i < 20; i++) {
    long long off = (long long)((i * 5 + 1) % 28) * VC_MB + 12345;
    int fd = connect_loopback(port, 65536);
    char req[512], hdr[2048]; unsigned char left[4096], buf[65536];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=%lld-\r\nConnection: close\r\n\r\n", path, off);
    int st = 0; size_t ll = 0;
    int ok = fd >= 0 && send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == 206;
    long long got = (long long)ll;
    if (ok && ll > 0) ok = verify_bytes(left, off, ll);
    while (ok && got < 131072) {
      ssize_t k = recv(fd, buf, (size_t)(131072 - got), 0);
      if (k <= 0) { ok = 0; break; }
      if (!verify_bytes(buf, off + got, (size_t)k)) { ok = 0; break; }
      got += (long long)k;
    }
    if (fd >= 0) close(fd);
    if (!ok) settledOk = 0;
  }

  for (int i = 0; i < 40 && __atomic_load_n(&gClients, __ATOMIC_ACQUIRE) > 0; i++) usleep(25000);
  int waitersNow = -1;
  long long wantNow = 0;
  pthread_mutex_lock(&gMu);
  if (gCur) {
    pthread_mutex_lock(&gCur->mu);
    waitersNow = __atomic_load_n(&gCur->waiters, __ATOMIC_ACQUIRE);
    wantNow = gCur->wantPos;
    pthread_mutex_unlock(&gCur->mu);
  }
  pthread_mutex_unlock(&gMu);
  CHECK("T7: 40 aborted scrubs + 20 settled seeks leave 0 corrupt bytes, gClients==0, waiters==0, wantPos==-1",
        settledOk && __atomic_load_n(&gClients, __ATOMIC_ACQUIRE) == 0 && waitersNow == 0 && wantNow == -1);
  vcache_close();
}

/* ---- T8: Settings (off->on, cap shrink from complete==1), offline roam, background pause ---- */
static void test_t8_settings_network_bg_transitions(void) {
  char url[512];
  VcacheStats vs;

  /* (a) Live off -> on recovery + background pause/resume + offline roam preserves gOnWifi */
  reset_mocks();
  __atomic_store_n(&gFileSize, 24LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 300, __ATOMIC_RELEASE);
  CHECK("T8a: open for settings/network/background transition test",
        vcache_open("https://cdn.example.com/t8_trans.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { if (vcache_stats(&vs) && vs.cached >= 2 * VC_MB) break; usleep(15000); }

  /* Brief offline roam MUST NOT flip gOnWifi to 0! */
  vcache_on_network_change(0, 0);
  CHECK("T8a: brief offline roam (online=0) preserves vcache_on_wifi() == 1", vcache_on_wifi() == 1);
  vcache_on_network_change(1, 0);
  CHECK("T8a: confirmed cellular (online=1, wifi=0) flips vcache_on_wifi() == 0 immediately", vcache_on_wifi() == 0);
  vcache_on_network_change(1, 1);
  CHECK("T8a: confirmed Wi-Fi (online=1, wifi=1) flips vcache_on_wifi() == 1 immediately", vcache_on_wifi() == 1);

  /* Background pause stops producer cleanly, resume finishes to 100% */
  vcache_set_background(1);
  usleep(120000);
  long long bgCached = vcache_stats(&vs) ? vs.cached : -1;
  usleep(150000);
  CHECK("T8a: vcache_set_background(1) pauses background producer",
        vcache_stats(&vs) && vs.cached == bgCached && !vs.complete);
  vcache_set_background(0);

  /* Live off -> on mid-playback recovers back into disk caching */
  snprintf(gVcMode, sizeof gVcMode, "off");
  vcache_settings_changed();
  usleep(80000);
  CHECK("T8a: passthrough mode reports vcache_ahead_bytes() == -1", vcache_ahead_bytes() == -1);
  snprintf(gVcMode, sizeof gVcMode, "smart");
  vcache_settings_changed();
  for (int i = 0; i < 160; i++) { if (vcache_stats(&vs) && vs.complete) break; usleep(25000); }
  CHECK("T8a: live off->on + bg resume reaches 100% complete",
        vcache_stats(&vs) && vs.complete && vs.cached == 24LL * VC_MB);

  /* Shrink budget while complete == 1 -> proactively trims down! */
  int canP = 0;
  pthread_mutex_lock(&gMu);
  if (gCur) {
    pthread_mutex_lock(&gCur->mu);
    canP = gCur->canPunch;
    gCur->budget = 14LL * VC_MB;
    gCur->evictResetGen++;
    pthread_cond_broadcast(&gCur->cv);
    pthread_mutex_unlock(&gCur->mu);
  }
  pthread_mutex_unlock(&gMu);
  if (canP) {
    for (int i = 0; i < 60; i++) { if (vcache_stats(&vs) && vs.cached <= 18LL * VC_MB) break; usleep(25000); }
    CHECK("T8b: shrinking budget while complete == 1 proactively evicts excess",
          vcache_stats(&vs) && vs.cached <= 18LL * VC_MB);
  }
  /* Round 2 A3 regression: low-disk reserve recovery lowers s->budget to prevent wrap-around thrash */
  {
    char dir[1024]; cache_dir(dir, sizeof dir);
    long long fr = free_mb_at(dir);
    if (fr > 32) {
      gTestReserveMb = fr - 4; /* only 4 MB above reserve */
      pthread_mutex_lock(&gMu);
      if (gCur) {
        pthread_mutex_lock(&gCur->mu);
        long long beforeB = gCur->budget = 1024LL * VC_MB;
        long long cB = gCur->cachedBytes;
        pthread_mutex_unlock(&gCur->mu);
        pthread_mutex_unlock(&gMu);
        clamp_budget_after_low_disk(gCur, dir);
        pthread_mutex_lock(&gMu);
        long long afterB = 0;
        if (gCur) { pthread_mutex_lock(&gCur->mu); afterB = gCur->budget; pthread_mutex_unlock(&gCur->mu); }
        pthread_mutex_unlock(&gMu);
        CHECK("T8b: clamp_budget_after_low_disk lowers s->budget to avoid wrap-around thrash",
              afterB < beforeB && afterB <= cB + 32 * VC_MB);
      } else {
        pthread_mutex_unlock(&gMu);
      }
      gTestReserveMb = 0;
    }
  }
  vcache_close();
}

/* ---- T9: Non-Range matrix, keep-alive mixed framing, and VC_MAX_CLIENTS=64 saturation recovery ---- */
static void test_t9_norange_keepalive_and_client_saturation(void) {
  char url[512];
  HttpResp r;

  /* (a) Chunked 200 OK (unknown size) fails init cleanly with 502 */
  reset_mocks();
  __atomic_store_n(&gMockStatus, 200, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockChunked200, 1, __ATOMIC_RELEASE);
  CHECK("T9a: open chunked 200 OK stream",
        vcache_open("https://cdn.example.com/t9_chunked.mkv", NULL, 0, url, sizeof url));
  CHECK("T9a: chunked 200 OK (unknown size) fails init cleanly with 502",
        http_req(url, "GET", NULL, &r) && r.status == 502);
  free(r.body);
  vcache_close();

  /* (b) Non-Range server that fits in budget serves 200 OK on bytes=0- and 501 on uncached bytes=12MB- */
  reset_mocks();
  __atomic_store_n(&gFileSize, 16LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockStatus, 200, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 500, __ATOMIC_RELEASE);
  CHECK("T9b: open non-Range server fitting in budget",
        vcache_open("https://cdn.example.com/t9_nr.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size == 16LL * VC_MB) break; usleep(15000); }
  CHECK("T9b: uncached non-zero Range on non-Range server returns 501",
        http_req(url, "GET", "bytes=12582912-", &r) && r.status == 501);
  free(r.body);
  CHECK("T9b: bytes=0- on non-Range server returns 200 OK with full exact file",
        http_req(url, "GET", "bytes=0-", &r) && r.status == 200 && r.len == (size_t)(16LL * VC_MB) && verify_bytes(r.body, 0, r.len));
  free(r.body);
  /* Round 2 A4 regression: non-Range passthrough from pos==0 must stream full 8 MB (not cut off at 4 MB!) */
  vcache_close();
  reset_mocks();
  __atomic_store_n(&gFileSize, 8LL * VC_MB, __ATOMIC_RELEASE);
  __atomic_store_n(&gMockStatus, 200, __ATOMIC_RELEASE);
  __atomic_store_n(&gChunkDelayUs, 500, __ATOMIC_RELEASE);
  CHECK("T9b2: open non-Range server for pos==0 passthrough regression",
        vcache_open("https://cdn.example.com/t9_nr_pass.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.size == 8LL * VC_MB) break; usleep(15000); }
  snprintf(gVcMode, sizeof gVcMode, "off");
  vcache_settings_changed();
  usleep(50000);
  pthread_mutex_lock(&gMu);
  if (gCur) { pthread_mutex_lock(&gCur->mu); gCur->nrg = 0; gCur->cachedBytes = 0; gCur->complete = 0; pthread_mutex_unlock(&gCur->mu); }
  pthread_mutex_unlock(&gMu);
  CHECK("T9b2: non-Range passthrough at pos==0 delivers full 8 MB bit-exact (no 4 MB cutoff)",
        http_req(url, "GET", "bytes=0-", &r) && r.status == 200 && r.len == (size_t)(8LL * VC_MB) && verify_bytes(r.body, 0, r.len));
  free(r.body);
  vcache_close();

  /* (c) Persistent HTTP/1.1 keep-alive mixed framing (HEAD -> 206 -> 416 -> multipart 206 -> HEAD) */
  reset_mocks();
  __atomic_store_n(&gFileSize, 4LL * VC_MB, __ATOMIC_RELEASE);
  CHECK("T9c: open for keep-alive mixed framing + client saturation test",
        vcache_open("https://cdn.example.com/t9_ka.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 60; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.complete) break; usleep(20000); }
  int port = 0; char path[256] = "";
  parse_url_port_path(url, &port, path, sizeof path);
  {
    int fd = connect_loopback(port, 65536);
    int mixOk = fd >= 0;
    const char *reqs[4] = {
      "HEAD %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n",
      "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-511\r\nConnection: keep-alive\r\n\r\n",
      "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=99999999-\r\nConnection: keep-alive\r\n\r\n",
      "HEAD %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"
    };
    int expSt[4] = { 200, 206, 416, 200 };
    long long expLen[4] = { 0, 512, 0, 0 };
    for (int i = 0; i < 4 && mixOk; i++) {
      char req[512], hdr[2048]; unsigned char left[4096], buf[2048];
      int rl = snprintf(req, sizeof req, reqs[i], path);
      int st = 0; size_t ll = 0;
      mixOk = send_all(fd, req, (size_t)rl) && read_http_headers(fd, hdr, sizeof hdr, &st, left, sizeof left, &ll) && st == expSt[i];
      long long need = expLen[i] - (long long)ll;
      while (mixOk && need > 0) {
        ssize_t k = recv(fd, buf, (size_t)(need < (long long)sizeof buf ? need : (long long)sizeof buf), 0);
        if (k <= 0) { mixOk = 0; break; }
        need -= (long long)k;
      }
    }
    if (fd >= 0) close(fd);
    CHECK("T9c: persistent keep-alive socket handles HEAD -> 206 -> 416 -> HEAD cleanly", mixOk);
  }

  /* (d) VC_MAX_CLIENTS (64) saturation + recovery */
  {
    int fds[70];
    int got503 = 0;
    for (int i = 0; i < 70; i++) fds[i] = -1;
    for (int i = 0; i < 66; i++) {
      fds[i] = connect_loopback(port, 16384);
      if (fds[i] >= 0) {
        /* Hold socket open with partial request header so server thread stays occupied */
        const char *half = "GET /v/";
        send_all(fds[i], half, strlen(half));
      }
    }
    usleep(80000);
    /* 67th+ client should hit VC_MAX_CLIENTS and get 503 cleanly */
    if (http_req(url, "HEAD", NULL, &r)) { if (r.status == 503) got503 = 1; free(r.body); }
    for (int i = 0; i < 66; i++) if (fds[i] >= 0) close(fds[i]);
    for (int i = 0; i < 60 && __atomic_load_n(&gClients, __ATOMIC_ACQUIRE) > 0; i++) usleep(25000);
    CHECK("T9d: >64 clients cleanly return 503 and server recovers to 200 after release",
          got503 && __atomic_load_n(&gClients, __ATOMIC_ACQUIRE) == 0
          && http_req(url, "HEAD", NULL, &r) && r.status == 200);
    free(r.body);
  }
  vcache_close();
}

/* ---- T10: Corner cases (url_safe_name dots, tiny/0-byte files, >32 ranges -> 400, helpers) ---- */
static void test_t10_corner_cases_and_helpers(void) {
  char nm[128], url[512];
  HttpResp r;

  url_safe_name("https://example.com/..", nm, sizeof nm);
  CHECK("T10: url_safe_name rejects '..' traversal", nm[0] == 0);
  url_safe_name("https://example.com/.hidden.mkv", nm, sizeof nm);
  CHECK("T10: url_safe_name rejects leading-dot filename", nm[0] == 0);
  url_safe_name("https://example.com/My.Movie.mkv?token=1", nm, sizeof nm);
  CHECK("T10: url_safe_name keeps clean basename", !strcmp(nm, "My.Movie.mkv"));

  /* > 32 ranges -> 400 Bad Request */
  {
    char bigRg[1024] = "bytes=";
    size_t o = 6;
    for (int i = 0; i < 35; i++) o += (size_t)snprintf(bigRg + o, sizeof bigRg - o, "%s%d-%d", i ? "," : "", i * 100, i * 100 + 10);
    RawRange rr[VC_MAX_PARTS];
    char hdr[1200];
    snprintf(hdr, sizeof hdr, "GET /v/1 HTTP/1.1\r\nRange: %s\r\n\r\n", bigRg);
    CHECK("T10: >32 ranges in Range header returns -1 (400 Bad Request)", parse_ranges(hdr, rr, VC_MAX_PARTS) == -1);
  }

  /* 0-byte file -> initFail -> 502 */
  reset_mocks();
  __atomic_store_n(&gFileSize, 0, __ATOMIC_RELEASE);
  CHECK("T10: open 0-byte file", vcache_open("https://cdn.example.com/empty.mkv", NULL, 0, url, sizeof url));
  CHECK("T10: 0-byte file fails init cleanly with 502", http_req(url, "GET", NULL, &r) && r.status == 502);
  free(r.body);
  vcache_close();

  /* 1-byte file -> exact 1 byte delivered */
  reset_mocks();
  __atomic_store_n(&gFileSize, 1, __ATOMIC_RELEASE);
  CHECK("T10: open 1-byte file", vcache_open("https://cdn.example.com/one.bin", NULL, 0, url, sizeof url));
  CHECK("T10: 1-byte file delivers exact byte on GET & 206",
        http_req(url, "GET", "bytes=0-0", &r) && r.status == 206 && r.len == 1 && verify_bytes(r.body, 0, 1));
  free(r.body);
  vcache_close();

  /* 16 KB file + vcache_has_range / vcache_ahead_bytes / vcache_starving */
  reset_mocks();
  __atomic_store_n(&gFileSize, 16384, __ATOMIC_RELEASE);
  CHECK("T10: open 16 KB file", vcache_open("https://cdn.example.com/tiny.mkv", NULL, 0, url, sizeof url));
  for (int i = 0; i < 40; i++) { VcacheStats vs; if (vcache_stats(&vs) && vs.complete) break; usleep(15000); }
  CHECK("T10: vcache_has_range, vcache_ahead_bytes, vcache_starving report exact state",
        vcache_has_range(0, 16384) == 1 && vcache_has_range(0, 1024 * 1024) == 1
        && vcache_ahead_bytes() == 16384 && vcache_starving() == 0);
  vcache_close();
}

int main(void) {
  gMainTid = pthread_self();
  snprintf(gDataDir, sizeof gDataDir, "%s/vcache_test_%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
  mkdir(gDataDir, 0755);
  /* Drop a stale s999_1.bin to verify sweep_thread removes it at vcache_init() */
  {
    char cp[560], cd[600], stale[700];
    snprintf(cp, sizeof cp, "%s/cache", gDataDir);
    mkdir(cp, 0755);
    snprintf(cd, sizeof cd, "%s/cache/vcache", gDataDir);
    mkdir(cd, 0755);
    snprintf(stale, sizeof stale, "%s/s999_1.bin", cd);
    FILE *f = fopen(stale, "wb");
    if (f) { fputs("stale", f); fclose(f); }
  }
  vcache_init();
  usleep(120000);
  {
    char stale[700];
    snprintf(stale, sizeof stale, "%s/cache/vcache/s999_1.bin", gDataDir);
    struct stat st;
    CHECK("sweep_thread removed stale s999_1.bin on vcache_init", stat(stale, &st) != 0);
  }

  test_ranges_and_parsers();
  test_full_fill_and_probes();
  test_upstream_protocol_edge_cases();
  test_eviction_toctou_and_pivot_stress();
  test_t1_pause_backpressure_and_teardown();
  test_t2_sliding_window_rolling_eviction_no_thrash();
  test_t3_overlapping_conns_and_eof_tail_probe();
  test_t4_seekprev_burst_multipart_and_starvation_gate();
  test_t5_upstream_faults_real_backoff_and_stall_recycle();
  test_t6_seek_latency_slas();
  test_t7_rapid_60_seek_storm();
  test_t8_settings_network_bg_transitions();
  test_t9_norange_keepalive_and_client_saturation();
  test_t10_corner_cases_and_helpers();

  vcache_shutdown();
  wait_all_pipes_freed();
  CHECK("ZERO store_get/store_bool calls ever occurred on background worker threads",
        __atomic_load_n(&gStoreCallsOnWorker, __ATOMIC_ACQUIRE) == 0);
  CHECK("ZERO NetPipe handle leaks across all sessions & stress tests",
        __atomic_load_n(&gPipesAlloc, __ATOMIC_ACQUIRE) == __atomic_load_n(&gPipesFreed, __ATOMIC_ACQUIRE));
  printf("\n%d passed, %d failed\n", gPass, gFail);
  return gFail ? 1 : 0;
}
