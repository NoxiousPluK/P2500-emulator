#ifndef P2500_SERIAL_H
#define P2500_SERIAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Port $04: the CPU card's output latch, and what is on the far end of it.
 *
 * Two of its bits are now accounted for, both by firmware that drives them:
 *
 *   bit 7  TXD, the bit-banged serial/printer line. Inverted: writing 1
 *          puts the line at SPACE, 0 leaves it at MARK (idle).
 *            - CBIOS's transmit ISR ($F597) writes start bit = $80, then
 *              the complemented byte LSB first, then stop bits = $00, one
 *              OUT per CTC channel 0 interrupt.
 *            - HWTEST V100 ("SLOW V24") does the same in software, timing
 *              each bit by polling CTC channel 0's counter.
 *          Measured in this emulator: CBIOS at 1200 baud 8N2 prints a
 *          Ctrl-P'd DIR listing; HWTEST at 9600 8N2 prints its own banner
 *          and RAM-test results.
 *
 *   bit 5  The beeper line, or at least the line BEL reaches. CBIOS's
 *          control-code table at $EF0D maps $07 to $EFEB, which writes
 *          port $04 twice under DI: (shadow AND $20), then with bit 5 set.
 *          HWTEST drives the same bit as a ~1.9 kHz square wave for ~0.1 s.
 *          What turns that into sound (the P2219 manual puts the beeper on
 *          the keyboard) is not known, so this models the LINE and reports
 *          what happened on it - it does not synthesise a tone.
 *
 * The shadow of the whole byte lives in CBIOS RAM at $FEE7; the remaining
 * bits are written but unidentified.
 *
 * DECODING IS EDGE-TIMED, NOT CBIOS-TIMED. The bit period is recovered from
 * the line itself (the mean of the shortest cluster of edge-to-edge
 * intervals), so any guest's output decodes - CBIOS's, HWTEST's, or a
 * program that bit-bangs the port on its own. Each port write is
 * timestamped with the CPU's T-state counter; nothing assumes one write per
 * bit cell.
 */

#define P2500_PORT04_TXD_BIT 7
#define P2500_PORT04_BEEP_BIT 5

#define P2500_SERIAL_EDGES 512   /* line transitions buffered while undecoded */
#define P2500_SERIAL_OUT 4096    /* decoded-byte ring the front-ends drain */
#define P2500_SERIAL_LINE 120    /* decoded text gathered per log line */

typedef struct {
    /* Diagnostics sink, pointed at the machine's own by p2500_init().
     * NULL is fine - the messages are simply discarded. */
    const P2500Log *log;
    bool verbose;       /* log every raw port $04 write */
    bool log_decoded;   /* log decoded text, a line at a time */
    unsigned long cpu_hz;
    unsigned long idle; /* T-states of silence that end a burst (20 ms) */

    uint8_t latch;      /* last value written to port $04 */
    unsigned long writes;

    /* TXD (bit 7), as a logical line: true = MARK. */
    bool txd_mark;
    unsigned long last_edge;     /* T-state of the last TXD transition */
    bool have_edge;
    unsigned long edge_t[P2500_SERIAL_EDGES];
    bool edge_mark[P2500_SERIAL_EDGES];
    unsigned edge_head, edge_count;
    unsigned long edges_dropped; /* buffer overflow - never expected */

    /* Bit-period estimate, in T-states: the mean of the cluster of
     * intervals around the shortest one seen. */
    unsigned long period_sum;
    unsigned period_n;
    unsigned long period;

    unsigned long bytes;          /* frames decoded */
    unsigned long framing_errors; /* stop bit sampled at SPACE */
    uint8_t out[P2500_SERIAL_OUT];
    unsigned long out_total;      /* bytes ever put in `out`; ring index = total % size */

    char line[P2500_SERIAL_LINE + 1];
    size_t line_len;

    /* Beeper line (bit 5). Activity is grouped into events separated by
     * P2500_SERIAL_IDLE of silence. */
    bool beep_level;
    bool beep_active;
    unsigned long beep_first, beep_last, beep_burst_edges;
    unsigned long beep_events;  /* completed events */
    unsigned long beep_edges;   /* every transition, ever */
    unsigned long beep_last_hz; /* last event's estimated frequency, 0 = not a tone */
    unsigned long beep_last_ms;
} P2500Serial;

void p2500_serial_init(P2500Serial *s, unsigned long cpu_hz);

/* A write to port $04, at CPU time `now` (T-states). */
void p2500_serial_out(P2500Serial *s, uint8_t value, unsigned long now);

/* Let time pass: decodes a frame whose stop bit is now due and closes a
 * beeper event that has gone quiet. Cheap - call it every step. */
void p2500_serial_poll(P2500Serial *s, unsigned long now);

/* Copy decoded bytes the caller has not yet seen. `*seen` is the caller's
 * own running count (start it at 0); returns how many bytes were copied,
 * at most `n`. If the ring overran, or the machine was rewound to before
 * `*seen`, the count is resynchronised and the missing bytes are lost. */
size_t p2500_serial_drain(const P2500Serial *s, unsigned long *seen,
                          uint8_t *buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif
