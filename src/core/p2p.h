/* Torrents, inside the app: the engine library is loaded and started the first time a torrent is
   played, keeps a small window of the film where the TV has room (flash, else RAM), serves the file on 127.0.0.1 for the player, and stops
   five minutes after the last film. Everything is called from the main thread. */
#ifndef SB_P2P_H
#define SB_P2P_H
#include <stdint.h>
typedef void (*P2pCb)(void *ud, const char *url, const char *err, uint64_t fileSize); /* url NULL on failure (err is for the user) */
int  p2p_available(void);                       /* the engine library is there, or a torrent server is set */
void p2p_server_init(void);                     /* once: the phone page's Save reaches this module */
unsigned p2p_server_gen(void);                  /* changes when the address is set or cleared from the phone */
int  p2p_server_set(void);                      /* Settings > Playback > Torrent server set (this device only): torrents download there */
void p2p_resolve(const char *p2pUrl, P2pCb cb, void *ud); /* p2p://<infohash>/<fileIdx>?tr=... ; one at a time (a new one replaces it) */
void p2p_cancel(void);                          /* Back while it resolves */
const char *p2p_status(void);                   /* the line for the player's art while resolving ("" while it is quick) */
const char *p2p_wait_reason(int waiting);       /* while the player waits (1): "" until it is slow (~7 s at the start, 3 s mid-film), then one short reason; 0 resets */
int  p2p_peer_line(char *out, int cap);         /* "12 peers · 2.4 MB/s" (" · USB" when the buffer is on the USB drive) while a torrent is active; 0 when there is none */
double p2p_rate(void);                         /* bytes a second the torrent comes at now (0: none) */
int  p2p_on_usb(void);                          /* the torrents' buffer is on the USB drive */
void p2p_pace(int playing, int buffering, double durationSec); /* the player, about once a second */
int  p2p_unsteady(void);                        /* the engine went down with the app twice in a row: the downloads' torrents wait for a hand */
void p2p_drop(const char *url);                 /* one torrent (p2p://<ih>...) and its data go, the others stay (a download done) */
void p2p_player_closed(void);                   /* the film's torrent and its data go (the downloads' stay); the engine stays warm a while */
/* downloads: one file of a torrent fetched whole, beside the film and other downloads (files of one pack too); cb once
   with the engine's address of the file. A handle (0: none), ended by p2p_fetch_end (the torrent goes when nothing else reads it) */
int  p2p_fetch(const char *p2pUrl, P2pCb cb, void *ud);
void p2p_fetch_end(int h);
int  p2p_fetch_stats(int h, uint32_t *peers, double *bytesPerSec); /* 1 while its file streams */
int  p2p_fetch_line(int h, char *out, int cap);  /* "12 peers · 2.4 MB/s" for that download alone; 0 before it has peers */                   /* torrents and their data go; the engine stays warm a while */
void p2p_player_switching(void); /* another source inside the player: the torrent kept until the next one is known (reused when it is the same) */
int  p2p_moved_recently(void);                  /* the window changed place in the last 30 s (a USB drive went): a stream error then is worth one retry */
void p2p_pump(void);
void p2p_connections_changed(void);              /* Settings > Playback > Torrent connections changed: applied at once */
void p2p_cache_changed(void);                    /* Settings > Playback > Video cache changed: window / pacing updated */
double p2p_cached_frac(void);                    /* approximate fraction [0..1] of active torrent resident on disk (0 if unknown) */
void p2p_shutdown(void);                        /* at exit: the engine stops (a few seconds at most) and its window files go */                            /* once per frame */
void p2p_storage_ctx(void); /* "[ctx] storage": the USB drive and the torrent window, for the reports (on a change) */
#endif
