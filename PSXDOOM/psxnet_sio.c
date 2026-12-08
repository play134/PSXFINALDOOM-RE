/*
 * psxnet_sio.c - PlayStation HAL for psxnet: interrupt driven SIO1 (serial port) driver.
 *
 * Replaces libcomb for the tolerant netcode. RX bytes are pulled from the 8-byte hardware
 * FIFO by the IRQ8 handler into a 1 KB ring, so nothing is lost while the game renders.
 * TX bytes go through a ring drained by the TX-ready interrupt (and by polling as a backup).
 *
 * Register reference: psx-spx "Serial Port (SIO)".
 * Wiring: link cable to another PS1, or a 3.3V USB-UART on the serial port running
 * tools/netbridge/netbridge.py. TX needs the CTS input asserted (peer RTS / bridge RTS).
 */
#include <sys/types.h>
#include <libetc.h>
#include <libapi.h>
#include <kernel.h>
#include "psxnet.h"

#define SIO1_DATA   (*(volatile unsigned char  *)0x1F801050)
#define SIO1_STAT   (*(volatile unsigned long  *)0x1F801054)
#define SIO1_MODE   (*(volatile unsigned short *)0x1F801058)
#define SIO1_CTRL   (*(volatile unsigned short *)0x1F80105A)
#define SIO1_BAUD   (*(volatile unsigned short *)0x1F80105E)
#define I_MASK      (*(volatile unsigned long  *)0x1F801074)

/* SIO_STAT */
#define ST_TXRDY    0x0001  /* TX can take a byte */
#define ST_RXNE     0x0002  /* RX FIFO not empty */
#define ST_ERRS     0x0038  /* parity / overrun / framing */

/* SIO_CTRL */
#define CT_TXEN     0x0001
#define CT_DTR      0x0002
#define CT_RXEN     0x0004
#define CT_ACK      0x0010
#define CT_RTS      0x0020
#define CT_RESET    0x0040
#define CT_TXIEN    0x0400
#define CT_RXIEN    0x0800

/* SIO_MODE: 8N1, baud factor x16 */
#define MODE_8N1_16 0x004E

/*
 * Baud = 33868800 / (16 * reload)
 *   reload 18 -> 117600  (use 115200 or 117647 on the bridge; FTDI handles 117647 exactly)
 *   reload 55 -> 38487   (original PSX Doom used 38400 through libcomb)
 */
#ifndef NET_BAUD_RELOAD
#define NET_BAUD_RELOAD 18
#endif

#define RXSIZE  1024
#define TXSIZE  512

static volatile nu8  rx_ring[RXSIZE];
static volatile int  rx_head, rx_tail;
static volatile nu8  tx_ring[TXSIZE];
static volatile int  tx_head, tx_tail;
static volatile unsigned short ctrl;
volatile nu32 sio_rx_overflow, sio_line_errors, sio_irq_count, sio_rx_bytes;

static void sio_irq(void)
{
    int work, next;

    sio_irq_count++;
    do
    {
        work = 0;
        SIO1_CTRL = ctrl | CT_ACK;      /* ack first so a new event re-raises the IRQ */

        while (SIO1_STAT & ST_RXNE)
        {
            nu8 b = SIO1_DATA;
            sio_rx_bytes++;
            next = (rx_head + 1) & (RXSIZE - 1);
            if (next != rx_tail)
            {
                rx_ring[rx_head] = b;
                rx_head = next;
            }
            else
                sio_rx_overflow++;
            work = 1;
        }

        if (SIO1_STAT & ST_ERRS)
        {
            sio_line_errors++;
            SIO1_CTRL = ctrl | CT_ACK;
        }

        if (ctrl & CT_TXIEN)
        {
            if (tx_tail == tx_head)
            {
                ctrl &= ~CT_TXIEN;
                SIO1_CTRL = ctrl;
            }
            else if (SIO1_STAT & ST_TXRDY)
            {
                SIO1_DATA = tx_ring[tx_tail];
                tx_tail = (tx_tail + 1) & (TXSIZE - 1);
                work = 1;
            }
        }
    } while (work);
}

void hal_init(void)
{
    int i;

    rx_head = rx_tail = tx_head = tx_tail = 0;

    SIO1_CTRL = CT_RESET;
    for (i = 0; i < 100; i++) { }
    SIO1_CTRL = 0;
    SIO1_MODE = MODE_8N1_16;
    SIO1_BAUD = NET_BAUD_RELOAD;

    /* RTS/DTR always asserted: the peer (or bridge) may always send. Our own flow
     * control lives in the protocol, the 1 KB RX ring absorbs bursts. */
    ctrl = CT_TXEN | CT_DTR | CT_RXEN | CT_RTS | CT_RXIEN;
    SIO1_CTRL = ctrl | CT_ACK;

    /* drop anything left in the FIFO */
    while (SIO1_STAT & ST_RXNE)
        (void)SIO1_DATA;

    InterruptCallback(8, sio_irq);
    I_MASK |= (1 << 8);
}

int hal_rx(nu8 *buf, int max)
{
    int n = 0;

    /* backup TX pump in case a TX-ready interrupt was missed */
    if (tx_head != tx_tail && (SIO1_STAT & ST_TXRDY))
    {
        EnterCriticalSection();
        if (tx_head != tx_tail && (SIO1_STAT & ST_TXRDY))
        {
            SIO1_DATA = tx_ring[tx_tail];
            tx_tail = (tx_tail + 1) & (TXSIZE - 1);
        }
        ExitCriticalSection();
    }

    while (n < max && rx_tail != rx_head)
    {
        buf[n++] = rx_ring[rx_tail];
        rx_tail = (rx_tail + 1) & (RXSIZE - 1);
    }
    return n;
}

int hal_tx_space(void)
{
    return (TXSIZE - 1) - ((tx_head - tx_tail) & (TXSIZE - 1));
}

void hal_tx(const nu8 *buf, int len)
{
    int i;

    for (i = 0; i < len; i++)
    {
        tx_ring[tx_head] = buf[i];
        tx_head = (tx_head + 1) & (TXSIZE - 1);
    }

    EnterCriticalSection();
    ctrl |= CT_TXIEN;
    SIO1_CTRL = ctrl;
    if (tx_head != tx_tail && (SIO1_STAT & ST_TXRDY))
    {
        SIO1_DATA = tx_ring[tx_tail];
        tx_tail = (tx_tail + 1) & (TXSIZE - 1);
    }
    ExitCriticalSection();
}

nu32 hal_ticks(void)
{
    return (nu32)VSync(-1);
}

void hal_idle(void)
{
    /* spin: the next packet should be consumed as soon as it lands */
}

nu32 hal_random(void)
{
    /* vblanks since boot and the hblank phase inside the current frame */
    nu32 a = (nu32)VSync(-1);
    nu32 b = (nu32)VSync(1);
    return (a * 1103515245u + 12345u) ^ (b << 16) ^ (b * 2654435761u);
}
