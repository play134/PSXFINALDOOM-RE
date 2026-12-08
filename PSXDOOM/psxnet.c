/*
 * psxnet.c - Latency-tolerant 2-player netcode core (platform independent)
 * See psxnet.h for the model and NETCODE.md for the wire protocol.
 *
 * Written in C89 so it builds with ccpsx (gcc 2.x) and with a modern PC gcc.
 */
#include "psxnet.h"

/* ---------------- wire format ----------------
 * frame := A5 5A type len payload[len] crcHi crcLo
 * crc   := CRC16-CCITT (poly 1021, init FFFF) over type,len,payload
 */
#define SOF0        0xA5
#define SOF1        0x5A
#define MAXPAYLOAD  120

#define T_HELLO     1   /* nonce4 ts2 echo2 held1 flags1 blob8                 */
#define T_START     2   /* p1nonce4 delay1                                      */
#define T_TICS      3   /* session1 epoch1 ack2 first2 count1 csframe2 cs1 csok1 {btn2 vbl1}*count */
#define T_ABORT     4   /* session1 epoch1                                      */

#define HF_ECHO     1   /* echo/held fields valid */
#define HF_HEARD    2   /* I know your nonce */
/* game tag for the bridge's matchmaking queue, in bits 2-7 of the HELLO flags byte
   (the peer tests only HF_ECHO and HF_HEARD): 2 = finaldoom */
#define HF_GAME     (2 << 2)

#define RING        64
#define RMASK       (RING-1)
#define MAXSEND     24  /* max inputs per TICS packet */

netstats_t net_stats;

/* Live debug block, readable from emulator RAM (find 'NDBG' in main.map). */
typedef struct
{
    nu32 magic;                 /* 'NDBG' */
    nu32 tx_hello, tx_start, tx_tics, tx_drops;
    nu32 rx_hello, rx_start, rx_tics, rx_abort;
    nu32 connect_loops, connect_vbl;
    nu32 err_count;
    nu32 err_code, err_frame, err_epoch;
    nu32 err_my_cs, err_peer_cs, err_cs_frame;
    nu32 epoch, frame, rem_next, loc_next, peer_ack, role, delay;
    nu32 phase;                 /* 1 connect, 2 barrier, 3 frame wait, 4 end loop, 0 idle */
    nu32 barrier_vbl;
} netdebug_t;
netdebug_t net_debug;
int net_force_delay = 0;

/* ---------------- session state ---------------- */
static int  role;               /* 0 or 1 */
static int  delay;              /* frames */
static nu8  session;            /* tags TICS/ABORT packets of this connection */
static int  connected;
static int  start_acked;        /* player 0: peer has seen START */
static nu32 my_nonce, peer_nonce;

/* current epoch */
static nu8  epoch;
static int  peer_in_epoch;      /* got a packet of the current epoch */
static int  aborted;            /* peer aborted the current epoch */
static int  desync;
static nu16 frame;              /* next frame to execute */
static netinput_t loc[RING];    /* our inputs, indexed by frame */
static netinput_t rem[RING];    /* peer inputs */
static nu16 loc_next;           /* frames [0,loc_next) of local input exist */
static nu16 rem_next;           /* frames [0,rem_next) of peer input received (contiguous) */
static nu16 peer_ack;           /* peer has our frames [0,peer_ack) */
static nu8  cs_hist[RING];
static nu16 cs_count;           /* checksums known for frames [0,cs_count) */
static int  peer_cs_valid;
static nu16 peer_cs_frame;
static nu8  peer_cs;

/* previous epoch, kept so a peer still finishing it can be fed */
static int  old_valid;
static nu8  old_epoch;
static netinput_t old_loc[RING];
static nu16 old_loc_next, old_peer_ack, old_rem_next;
static int  peer_in_old;        /* last packet from peer was of old_epoch */

/* ---------------- CRC ---------------- */
static nu16 crc16(const nu8 *p, int n)
{
    nu16 crc = 0xFFFF;
    int i;
    while (n--)
    {
        crc ^= (nu16)(*p++) << 8;
        for (i = 0; i < 8; i++)
            crc = (crc & 0x8000) ? (nu16)((crc << 1) ^ 0x1021) : (nu16)(crc << 1);
    }
    return crc;
}

/* ---------------- TX ---------------- */
static void send_packet(int type, const nu8 *payload, int len)
{
    nu8 buf[MAXPAYLOAD + 6];
    nu16 crc;
    int i;

    if (len > MAXPAYLOAD)
        return;
    if (hal_tx_space() < len + 6)
    {
        net_debug.tx_drops++;
        return;
    }
    if (type == T_HELLO) net_debug.tx_hello++;
    else if (type == T_START) net_debug.tx_start++;
    else if (type == T_TICS) net_debug.tx_tics++;     /* drop: the next packet carries the same information */

    buf[0] = SOF0;
    buf[1] = SOF1;
    buf[2] = (nu8)type;
    buf[3] = (nu8)len;
    for (i = 0; i < len; i++)
        buf[4 + i] = payload[i];
    crc = crc16(buf + 2, len + 2);
    buf[4 + len] = (nu8)(crc >> 8);
    buf[5 + len] = (nu8)crc;
    hal_tx(buf, len + 6);
    net_stats.packets_tx++;
}

#define PUT16(p,v)  ((p)[0] = (nu8)((v) >> 8), (p)[1] = (nu8)(v))
#define PUT32(p,v)  (PUT16(p, (v) >> 16), PUT16((p) + 2, v))
#define GET16(p)    ((nu16)(((p)[0] << 8) | (p)[1]))
#define GET32(p)    (((nu32)GET16(p) << 16) | GET16((p) + 2))

static void send_tics_from(nu8 ep, const netinput_t *ring, nu16 ack, nu16 from, nu16 to)
{
    nu8 p[11 + MAXSEND * 3];
    int count, i, n;
    nu16 f;

    count = (nu16)(to - from);
    if (count < 0 || count > RING)
        count = 0;
    if (count > MAXSEND)
        count = MAXSEND;

    p[0] = session;
    p[1] = ep;
    PUT16(p + 2, ack);
    PUT16(p + 4, from);
    p[6] = (nu8)count;
    if (ep == epoch && cs_count > 0)
    {
        PUT16(p + 7, (nu16)(cs_count - 1));
        p[9] = cs_hist[(cs_count - 1) & RMASK];
        p[10] = 1;
    }
    else
    {
        PUT16(p + 7, 0);
        p[9] = 0;
        p[10] = 0;
    }
    n = 11;
    for (i = 0; i < count; i++)
    {
        f = (nu16)(from + i);
        PUT16(p + n, ring[f & RMASK].buttons);
        p[n + 2] = ring[f & RMASK].vbls;
        n += 3;
    }
    send_packet(T_TICS, p, n);
}

static void send_tics(void)
{
    send_tics_from(epoch, loc, rem_next, peer_ack, loc_next);
}

static void send_old_tics(void)
{
    if (old_valid && peer_in_old)
        send_tics_from(old_epoch, old_loc, old_rem_next, old_peer_ack, old_loc_next);
}

static void send_abort(void)
{
    nu8 p[2];
    p[0] = session;
    p[1] = epoch;
    send_packet(T_ABORT, p, 2);
}

/* ---------------- handshake state ---------------- */
static nu8  my_blob_copy[NET_BLOBSIZE];
static nu8 *peer_blob_out;
static int  heard_peer;         /* we know peer_nonce */
static int  peer_heard_me;
static nu16 last_peer_ts;
static nu32 last_peer_ts_at;
static int  have_peer_ts;
static int  rtt_samples;
static int  rtt_best;
static int  got_start;

static void send_hello(void)
{
    nu8 p[10 + NET_BLOBSIZE];
    nu32 now = hal_ticks();
    nu32 held;
    int i;

    PUT32(p, my_nonce);
    PUT16(p + 4, (nu16)now);
    held = have_peer_ts ? now - last_peer_ts_at : 0;
    if (held > 255) held = 255;
    PUT16(p + 6, last_peer_ts);
    p[8] = (nu8)held;
    p[9] = (nu8)(HF_GAME | (have_peer_ts ? HF_ECHO : 0) | (heard_peer ? HF_HEARD : 0));
    for (i = 0; i < NET_BLOBSIZE; i++)
        p[10 + i] = my_blob_copy[i];
    send_packet(T_HELLO, p, 10 + NET_BLOBSIZE);
}

static void send_start(void)
{
    nu8 p[5];
    PUT32(p, peer_nonce);
    p[4] = (nu8)delay;
    send_packet(T_START, p, 5);
}

/* ---------------- RX handlers ---------------- */
static void on_hello(const nu8 *p, int len)
{
    nu32 nonce;
    int i, rtt;

    if (len < 10 + NET_BLOBSIZE || connected)
        return;
    nonce = GET32(p);
    if (heard_peer && nonce != peer_nonce)
    {
        /* peer restarted its handshake: forget what we knew */
        rtt_samples = 0;
        rtt_best = 9999;
        peer_heard_me = 0;
    }
    peer_nonce = nonce;
    heard_peer = 1;
    last_peer_ts = GET16(p + 4);
    last_peer_ts_at = hal_ticks();
    have_peer_ts = 1;
    if (p[9] & HF_HEARD)
        peer_heard_me = 1;
    if (p[9] & HF_ECHO)
    {
        rtt = (nu16)((nu16)hal_ticks() - GET16(p + 6)) - p[8];
        if (rtt >= 0 && rtt < 2000)
        {
            if (rtt < rtt_best)
                rtt_best = rtt;
            rtt_samples++;
        }
    }
    for (i = 0; i < NET_BLOBSIZE; i++)
        peer_blob_out[i] = p[10 + i];
}

static void on_start(const nu8 *p, int len)
{
    if (len < 5 || connected || !heard_peer)
        return;
    if (GET32(p) != my_nonce)
        return;     /* stale START from another session */
    delay = p[4];
    if (delay < 1 || delay > NET_MAX_DELAY)
        delay = NET_MIN_DELAY;
    got_start = 1;
}

static void check_desync(void)
{
    if (!peer_cs_valid)
        return;
    if (peer_cs_frame < cs_count && (nu16)(cs_count - peer_cs_frame) <= RING)
    {
        if (cs_hist[peer_cs_frame & RMASK] != peer_cs && !desync)
        {
            desync = 1;
            net_debug.err_my_cs = cs_hist[peer_cs_frame & RMASK];
            net_debug.err_peer_cs = peer_cs;
            net_debug.err_cs_frame = peer_cs_frame;
        }
        peer_cs_valid = 0;
    }
}

static void on_tics(const nu8 *p, int len)
{
    nu8 ep;
    nu16 ack, first, f;
    int count, i, n;

    if (len < 11 || !connected || p[0] != session)
        return;
    start_acked = 1;
    ep = p[1];
    ack = GET16(p + 2);
    first = GET16(p + 4);
    count = p[6];
    if (len < 11 + count * 3)
        return;

    if (ep != epoch)
    {
        if (old_valid && ep == old_epoch)
        {
            peer_in_old = 1;
            if ((nu16)(ack - old_peer_ack) < RING)
                old_peer_ack = ack;
        }
        return;     /* future or ancient epoch: ignore */
    }

    peer_in_epoch = 1;
    peer_in_old = 0;

    /* acks only move forward (packets may arrive reordered by UDP) */
    if ((nu16)(ack - peer_ack) < RING && (nu16)(loc_next - ack) < RING)
        peer_ack = ack;

    /* accept inputs that extend our contiguous range */
    n = 11;
    for (i = 0; i < count; i++, n += 3)
    {
        f = (nu16)(first + i);
        if (f == rem_next)
        {
            rem[f & RMASK].buttons = GET16(p + n);
            rem[f & RMASK].vbls = p[n + 2];
            rem_next++;
        }
    }

    if (p[10])
    {
        peer_cs_valid = 1;
        peer_cs_frame = GET16(p + 7);
        peer_cs = p[9];
        check_desync();
    }
}

static void on_abort(const nu8 *p, int len)
{
    if (len < 2 || !connected || p[0] != session)
        return;
    if (p[1] == epoch)
        aborted = 1;
}

/* ---------------- RX parser ---------------- */
static int  rx_state;
static int  rx_len, rx_pos;
static nu8  rx_frame[2 + MAXPAYLOAD];   /* type, len, payload */
static nu8  rx_crc_hi;

static void dispatch(void)
{
    const nu8 *p = rx_frame + 2;
    switch (rx_frame[0])
    {
    case T_HELLO: net_debug.rx_hello++; on_hello(p, rx_len); break;
    case T_START: net_debug.rx_start++; on_start(p, rx_len); break;
    case T_TICS:  net_debug.rx_tics++;  on_tics(p, rx_len);  break;
    case T_ABORT: net_debug.rx_abort++; on_abort(p, rx_len); break;
    }
}

static void rx_byte(nu8 b)
{
    switch (rx_state)
    {
    case 0: if (b == SOF0) rx_state = 1; break;
    case 1: rx_state = (b == SOF1) ? 2 : (b == SOF0 ? 1 : 0); break;
    case 2: rx_frame[0] = b; rx_state = 3; break;
    case 3:
        rx_frame[1] = b;
        rx_len = b;
        rx_pos = 0;
        rx_state = (rx_len > MAXPAYLOAD) ? 0 : (rx_len ? 4 : 5);
        break;
    case 4:
        rx_frame[2 + rx_pos++] = b;
        if (rx_pos == rx_len) rx_state = 5;
        break;
    case 5: rx_crc_hi = b; rx_state = 6; break;
    case 6:
        rx_state = 0;
        if (crc16(rx_frame, rx_len + 2) == (nu16)((rx_crc_hi << 8) | b))
        {
            net_stats.packets_rx++;
            dispatch();
        }
        else
            net_stats.crc_errors++;
        break;
    }
}

static void poll(void)
{
    nu8 buf[64];
    int n, i;

    while ((n = hal_rx(buf, sizeof(buf))) > 0)
        for (i = 0; i < n; i++)
            rx_byte(buf[i]);
}

/* ---------------- public API ---------------- */
void NET_Init(void)
{
    hal_init();
    rx_state = 0;
    connected = 0;
}

int NET_Connect(int (*cancelfn)(void), const nu8 *my_blob, nu8 *peer_blob, int *player)
{
    nu32 now, last_tx, first_sample_at;
    int i;

    for (i = 0; i < NET_BLOBSIZE; i++)
        my_blob_copy[i] = my_blob[i];
    peer_blob_out = peer_blob;

    connected = 0;
    old_valid = 0;
    epoch = 0;
    heard_peer = peer_heard_me = have_peer_ts = got_start = 0;
    rtt_samples = 0;
    rtt_best = 9999;
    start_acked = 0;
    net_stats.stalls = net_stats.stall_vbls = 0;

    do { my_nonce = hal_random(); } while (my_nonce == 0);

    last_tx = hal_ticks() - 100;
    first_sample_at = 0;
    net_debug.magic = 0x4E444247;   /* 'NDBG' */
    net_debug.phase = 1;
    net_debug.connect_loops = 0;
    net_debug.connect_vbl = hal_ticks();

    for (;;)
    {
        net_debug.connect_loops++;
        if (cancelfn && cancelfn())
        {
            net_debug.phase = 0;
            return NET_CANCEL;
        }

        poll();
        now = hal_ticks();

        if (heard_peer && peer_nonce == my_nonce)
        {
            /* astronomically unlikely, but both would pick the same role */
            do { my_nonce = hal_random(); } while (my_nonce == 0 || my_nonce == peer_nonce);
            heard_peer = peer_heard_me = 0;
        }

        if (heard_peer)
            role = (my_nonce < peer_nonce) ? 0 : 1;

        if (rtt_samples == 1 && first_sample_at == 0)
            first_sample_at = now | 1;

        if (heard_peer && role == 0 && peer_heard_me && rtt_samples > 0 &&
            (rtt_samples >= 6 || (now - first_sample_at) > 90))
        {
            /* frames run ~3 vblanks; inputs must survive one-way latency + jitter */
            if (net_force_delay)
                delay = net_force_delay;
            else
                delay = rtt_best / 6 + 2;
            if (delay < NET_MIN_DELAY) delay = NET_MIN_DELAY;
            if (delay > NET_MAX_DELAY) delay = NET_MAX_DELAY;
            send_start();
            break;
        }

        if (got_start && role == 1)
            break;

        if ((now - last_tx) >= 4)
        {
            send_hello();
            last_tx = now;
        }
        hal_idle();
    }

    session = (nu8)((my_nonce ^ peer_nonce) ^ ((my_nonce ^ peer_nonce) >> 8) ^
                    ((my_nonce ^ peer_nonce) >> 16) ^ ((my_nonce ^ peer_nonce) >> 24));
    connected = 1;
    net_debug.connect_vbl = hal_ticks() - net_debug.connect_vbl;
    net_debug.role = role;
    net_debug.delay = delay;
    net_debug.phase = 0;
    net_stats.rtt_vbl = rtt_best;
    net_stats.delay = delay;
    *player = role;
    return NET_OK;
}

static void reset_epoch_state(void)
{
    int i;

    frame = 0;
    rem_next = 0;
    loc_next = 0;
    cs_count = 0;
    peer_cs_valid = 0;
    peer_in_epoch = 0;
    aborted = 0;
    desync = 0;

    /* the first 'delay' frames have no real input on either side */
    for (i = 0; i < delay; i++)
    {
        loc[i].buttons = 0; loc[i].vbls = 0;
        rem[i].buttons = 0; rem[i].vbls = 0;
    }
    loc_next = (nu16)delay;
    rem_next = (nu16)delay;
    peer_ack = (nu16)delay;
}

void NET_BeginLoop(void)
{
    nu32 now, last_tx;

    epoch++;
    if (epoch == 0)
        epoch = 1;
    reset_epoch_state();
    net_debug.phase = 2;
    net_debug.epoch = epoch;
    net_debug.barrier_vbl = hal_ticks();

    last_tx = hal_ticks() - 100;
    while (!peer_in_epoch)
    {
        poll();
        now = hal_ticks();
        if ((now - last_tx) >= 4)
        {
            if (role == 0 && !start_acked)
                send_start();
            send_old_tics();
            send_tics();        /* count 0: just announces the new epoch */
            last_tx = now;
        }
        hal_idle();
    }
    old_valid = 0;
    net_debug.barrier_vbl = hal_ticks() - net_debug.barrier_vbl;
    net_debug.phase = 0;
    send_tics();
}

static int frame_error(int code)
{
    net_debug.err_count++;
    net_debug.err_code = code;
    net_debug.err_frame = frame;
    net_debug.err_epoch = epoch;
    net_debug.phase = 0;
    return code;
}

int NET_Frame(const netinput_t *local, nu8 checksum, netinput_t out[2])
{
    nu32 start, now, last_tx;
    int stalled = 0;

    cs_hist[frame & RMASK] = checksum;
    cs_count = (nu16)(frame + 1);

    loc[loc_next & RMASK] = *local;
    loc_next++;

    poll();
    check_desync();
    send_tics();
    start = last_tx = hal_ticks();

    net_debug.phase = 3;
    for (;;)
    {
        if (desync)  return frame_error(NET_DESYNC);
        if (aborted) return frame_error(NET_ABORTED);
        if ((nu16)(rem_next - frame) > 0 && (nu16)(rem_next - frame) < RING)
            break;

        stalled = 1;
        now = hal_ticks();
        if ((now - start) > NET_TIMEOUT_VBL)
            return frame_error(NET_TIMEOUT);
        if ((now - last_tx) >= NET_RESEND_VBL)
        {
            send_tics();
            last_tx = now;
        }
        hal_idle();
        poll();
        check_desync();
    }

    if (stalled)
    {
        net_stats.stalls++;
        net_stats.stall_vbls += hal_ticks() - start;
    }

    out[role]     = loc[frame & RMASK];
    out[role ^ 1] = rem[frame & RMASK];
    frame++;
    net_debug.phase = 0;
    net_debug.frame = frame;
    net_debug.rem_next = rem_next;
    net_debug.loc_next = loc_next;
    net_debug.peer_ack = peer_ack;
    return NET_OK;
}

void NET_EndLoop(int error)
{
    nu32 start, now, last_tx;
    int i;

    if (error)
    {
        for (i = 0; i < 3; i++)
            send_abort();
        old_valid = 0;
        return;
    }

    /* keep our inputs available until the peer has executed the same frames */
    old_valid = 1;
    old_epoch = epoch;
    for (i = 0; i < RING; i++)
        old_loc[i] = loc[i];
    old_loc_next = loc_next;
    old_rem_next = rem_next;

    start = last_tx = hal_ticks();
    for (;;)
    {
        poll();
        if ((nu16)(peer_ack - frame) < RING)   /* peer_ack >= frame */
            break;
        now = hal_ticks();
        if ((now - start) > 60)
            break;  /* NET_BeginLoop keeps feeding the peer if it still needs us */
        if ((now - last_tx) >= NET_RESEND_VBL)
        {
            send_tics();
            last_tx = now;
        }
        hal_idle();
    }
    old_peer_ack = peer_ack;
    peer_in_old = 1;
    send_tics();
}
