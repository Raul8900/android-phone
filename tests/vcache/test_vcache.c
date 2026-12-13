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
static int gPipesAlloc = 0, gPipesFreed = 0;
static int gPipeCalls = 0, gProdCalls = 0, gMultiUpCalls = 0;

struct NetPipe { int id; };

static unsigned char pattern_byte(long long off) {
  return (unsigned char)((off * 131LL + (off >> 8) * 17LL + (off >> 16) * 53LL) & 0xFF);
}

NetPipe *net_pipe_new(void) {
  NetPipe *p = calloc(1, sizeof *p);
  if (p) p->id = __atomic_add_fetch(&gPipesAlloc, 1, __ATOMIC_RELAXED);
  return p;
}
void net_pipe_free(NetPipe *p) {
  if (!p) return;
  __atomic_add_fetch(&gPipesFreed, 1, __ATOMIC_RELAXED);
  free(p);
}

int net_pipe_run(NetPipe *p, const char *url, const char *headers, int head,
                 NetHdrSink hs, NetSink sink, void *ud, int stallSec, long connectMs) {
  (void)p; (void)url; (void)stallSec; (void)connectMs;
  __atomic_add_fetch(&gPipeCalls, 1, __ATOMIC_RELAXED);

  long long fsz = __atomic_load_n(&gFileSize, __ATOMIC_ACQUIRE);

  /* Fault injection: transient 503 text/html on first N attempts */
  int fn = __atomic_load_n(&gMockFailFirstN, __ATOMIC_ACQUIRE);
  if (fn > 0 && __atomic_sub_fetch(&gMockFailFirstN, 1, __ATOMIC_ACQ_REL) >= 0) {
    hs("HTTP/1.1 503 Service Unavailable\r\n", ud);
    hs("Content-Type: text/html\r\n", ud);
    hs("Content-Length: 11\r\n", ud);
    hs("\r\n", ud);
    if (!head && sink) sink((const unsigned char *)"unavailable", 11, ud);
    return 503;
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
    unsigned char chunk[16384];
    for (int i = 0; i < np; i++) {
      if (!sink((const unsigned char *)ph[i], (size_t)phl[i], ud)) return -1;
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
  if (openEnd)
    __atomic_add_fetch(&gProdCalls, 1, __ATOMIC_RELAXED);
  if (to >= fsz) to = fsz - 1;

  if (__atomic_load_n(&gMockForce200OnNonZero, __ATOMIC_ACQUIRE) && from > 0) {
    hs("HTTP/1.1 200 OK\r\n", ud);
    hs("Content-Type: text/plain\r\n", ud);
    hs("Content-Length: 42\r\n", ud);
    hs("\r\n", ud);
    unsigned char msg[42]; memset(msg, 'x', sizeof msg);
    if (!head && sink && !sink(msg, sizeof msg, ud)) return -1;
    return 200;
  }

  int st = __atomic_load_n(&gMockStatus, __ATOMIC_ACQUIRE);
  char h[256];
  if (st >= 400) {
    snprintf(h, sizeof h, "HTTP/1.1 %d Error\r\n", st); hs(h, ud);
    hs("Content-Length: 0\r\n", ud);
    hs("\r\n", ud);
    return st;
  }
  if (st == 200) {
    from = 0; to = fsz - 1;
    hs("HTTP/1.1 200 OK\r\n", ud);
    snprintf(h, sizeof h, "Content-Type: %s\r\n", gMockCtype); hs(h, ud);
    snprintf(h, sizeof h, "Content-Length: %lld\r\n", fsz); hs(h, ud);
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
  if (head) return st;

  int dropAt = __atomic_load_n(&gMockDropAfter, __ATOMIC_ACQUIRE);
  unsigned char chunk[32768];
  long long pos = from, sent = 0;
  while (pos <= to) {
    long long n = to - pos + 1;
    if (n > (long long)sizeof chunk) n = (long long)sizeof chunk;
    if (dropAt > 0 && sent + n > dropAt) n = dropAt - sent;
    if (n <= 0) return 0; /* simulated TCP drop */
    for (long long i = 0; i < n; i++) chunk[i] = pattern_byte(pos + i);
    if (!sink(chunk, (size_t)n, ud)) return -1;
    pos += n; sent += n;
    if (dropAt > 0 && sent >= dropAt) return 0;
    int d = __atomic_load_n(&gChunkDelayUs, __ATOMIC_ACQUIRE);
    if (d > 0) usleep((useconds_t)d);
  }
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
  __atomic_store_n(&gWifi, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&gPipeCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gProdCalls, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gMultiUpCalls, 0, __ATOMIC_RELEASE);
  gVcMobile = 0;
  snprintf(gVcMode, sizeof gVcMode, "smart");
  snprintf(gMockCtype, sizeof gMockCtype, "video/x-matroska");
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

  /* (d) Mobile-data on 200 OK server MUST still cap at VC_MOBILE_STEP (8 MB)! */
  reset_mocks();
  __atomic_store_n(&gMockStatus, 200, __ATOMIC_RELEASE);
  __atomic_store_n(&gWifi, 0, __ATOMIC_RELEASE);
  gVcMobile = 0;
  CHECK("open 200 OK server on mobile data",
        vcache_open("https://cdn.example.com/mobile200.mkv", NULL, 0, url, sizeof url));
  usleep(250000);
  VcacheStats st;
  CHECK("mobile data caps even 200 OK server at VC_MOBILE_STEP (8 MB)",
        vcache_stats(&st) && st.cached == VC_MOBILE_STEP && !st.complete);
  vcache_close();

  /* (e) Mobile-data normal 206 + live toggle videoCacheMobile=1 resumes to 100% */
  reset_mocks();
  __atomic_store_n(&gWifi, 0, __ATOMIC_RELEASE);
  gVcMobile = 0;
  CHECK("open 206 server on mobile data",
        vcache_open("https://cdn.example.com/mobile206.mkv", NULL, 0, url, sizeof url));
  usleep(250000);
  CHECK("mobile data pauses after 8 MB step with pausedMobile == 1",
        vcache_stats(&st) && st.pausedMobile == 1 && st.cached == VC_MOBILE_STEP && !st.complete);
  gVcMobile = 1;
  vcache_settings_changed();
  for (int i = 0; i < 60; i++) {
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

int main(void) {
  gMainTid = pthread_self();
  snprintf(gDataDir, sizeof gDataDir, "%s/vcache_test_%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
  mkdir(gDataDir, 0755);
  vcache_init();

  test_ranges_and_parsers();
  test_full_fill_and_probes();
  test_upstream_protocol_edge_cases();
  test_eviction_toctou_and_pivot_stress();

  vcache_shutdown();
  wait_all_pipes_freed();
  CHECK("ZERO store_get/store_bool calls ever occurred on background worker threads",
        __atomic_load_n(&gStoreCallsOnWorker, __ATOMIC_ACQUIRE) == 0);
  CHECK("ZERO NetPipe handle leaks across all sessions & stress tests",
        __atomic_load_n(&gPipesAlloc, __ATOMIC_ACQUIRE) == __atomic_load_n(&gPipesFreed, __ATOMIC_ACQUIRE));
  printf("\n%d passed, %d failed\n", gPass, gFail);
  return gFail ? 1 : 0;
}
