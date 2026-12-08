/*
 * psxnet.h - Latency-tolerant 2-player netcode for PSX Doom (link cable / serial<->UDP bridge)
 *
 * Model: deterministic lockstep with input delay.
 *   - Each console samples its pad at frame n and schedules it for frame n+delay.
 *   - Every packet carries all inputs the peer has not acknowledged yet (redundancy),
 *     so a lost packet is repaired by the next one; no retransmission timers needed.
 *   - Each MiniLoop is an "epoch"; frame counters restart at 0 and a barrier aligns
 *     both consoles at the start of every loop.
 *   - A one-byte state checksum is exchanged to detect desyncs (like the original game).
 *
 * The core (psxnet.c) is hardware independent. It talks to the outside world only
 * through the HAL below, implemented by psxnet_sio.c on the PlayStation (SIO1 driver)
 * and by tools/netbridge/test/hal_pc.c on a PC (test harness).
 */
#ifndef PSXNET_H
#define PSXNET_H

typedef unsigned char  nu8;
typedef unsigned short nu16;
typedef unsigned int   nu32;

/* ---- tunables ---- */
#define NET_MIN_DELAY       2           /* frames */
#define NET_MAX_DELAY       8           /* frames */
#define NET_TIMEOUT_VBL     (60*15)     /* stall this long waiting for the peer -> NET_TIMEOUT */
#define NET_RESEND_VBL      2           /* while stalled, resend our window every N vblanks */
#define NET_BLOBSIZE        8           /* opaque setup data exchanged at connect time */

/* ---- results ---- */
#define NET_OK          0
#define NET_CANCEL      1
#define NET_TIMEOUT     2
#define NET_DESYNC      3
#define NET_ABORTED     4

typedef struct
{
    nu16 buttons;   /* low 16 bits of PadRead() */
    nu8  vbls;      /* vblanks the frame took (vblsinframe) */
} netinput_t;

typedef struct
{
    int  rtt_vbl;       /* best round trip measured in the handshake */
    int  delay;         /* input delay in frames chosen by player 0 */
    nu32 stalls;        /* frames that had to wait for the peer */
    nu32 stall_vbls;    /* total vblanks spent waiting */
    nu32 packets_tx, packets_rx, crc_errors;
} netstats_t;

extern netstats_t net_stats;
extern int net_force_delay;     /* 0 = automatic from RTT, else fixed delay in frames */

/* Initialise the transport (call once at boot). */
void NET_Init(void);

/*
 * Handshake with the other console. Blocks until connected or cancelfn() returns non-zero.
 * my_blob:   NET_BLOBSIZE bytes sent to the peer (game settings / button config).
 * peer_blob: receives the peer's blob.
 * *player:   receives 0 or 1. Player 0's settings are authoritative.
 */
int  NET_Connect(int (*cancelfn)(void), const nu8 *my_blob, nu8 *peer_blob, int *player);

/* Barrier at the start of each MiniLoop. Starts a new epoch, frame counter back to 0. */
void NET_BeginLoop(void);

/*
 * Exchange inputs for the next frame.
 *  local:    this console's input sampled now (applied 'delay' frames in the future)
 *  checksum: game state checksum *before* this frame runs (same on both consoles)
 *  out[0], out[1]: inputs of player 0 and player 1 to execute this frame
 */
int  NET_Frame(const netinput_t *local, nu8 checksum, netinput_t out[2]);

/* End of a MiniLoop. error != 0 tells the peer to abort its current loop too. */
void NET_EndLoop(int error);

/* ---- HAL (implemented per platform) ---- */
void hal_init(void);
int  hal_rx(nu8 *buf, int max);         /* non-blocking, returns bytes read */
int  hal_tx_space(void);
void hal_tx(const nu8 *buf, int len);    /* caller checked hal_tx_space() */
nu32 hal_ticks(void);                    /* 60 Hz-ish vblank counter */
void hal_idle(void);                     /* called while spinning */
nu32 hal_random(void);

#endif
