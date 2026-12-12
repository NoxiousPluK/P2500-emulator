#include "serial.h"
#include <stdio.h>
#include <string.h>

/* Every time below is a difference of two T-state counts, never an
 * absolute one, so the 32-bit `unsigned long` of the Windows build wraps
 * harmlessly. */

/* Not decoded until this many intervals agree on the bit period, unless
 * the line then goes idle - see decode(). Four is two or three characters
 * of ordinary text. */
#define PERIOD_CONFIDENT 4

void p2500_serial_init(P2500Serial *s, unsigned long cpu_hz) {
    /* Re-initialising a device must not silently take its diagnostics
     * away with it - a silent drop, which is a failure mode worth guarding
     * against explicitly. */
    const P2500Log *log = s->log;
    memset(s, 0, sizeof(*s));
    s->log = log;
    s->cpu_hz = cpu_hz;
    s->idle = cpu_hz / 50u; /* 20 ms: below 50 baud nothing is a bit cell */
    s->txd_mark = true;     /* latch clear = bit 7 clear = MARK */
}

static unsigned slot(const P2500Serial *s, unsigned i) {
    return (s->edge_head + i) % P2500_SERIAL_EDGES;
}

static void drop_edges(P2500Serial *s, unsigned n) {
    if (n > s->edge_count) n = s->edge_count;
    s->edge_head = slot(s, n);
    s->edge_count -= n;
}

static void flush_line(P2500Serial *s) {
    if (!s->line_len) return;
    s->line[s->line_len] = '\0';
    if (s->log_decoded)
        p2500_logf(s->log, P2500_LOG_INFO, "serial", "%s", s->line);
    s->line_len = 0;
}

static void emit(P2500Serial *s, uint8_t byte) {
    s->out[s->out_total % P2500_SERIAL_OUT] = byte;
    s->out_total++;
    s->bytes++;

    if (byte == '\r') return;
    if (byte == '\n') { flush_line(s); return; }
    char tmp[8];
    int len = (byte >= 0x20 && byte < 0x7F) ? snprintf(tmp, sizeof tmp, "%c", byte)
                                             : snprintf(tmp, sizeof tmp, "<%02X>", byte);
    if (s->line_len + (size_t)len > P2500_SERIAL_LINE) flush_line(s);
    memcpy(s->line + s->line_len, tmp, (size_t)len);
    s->line_len += (size_t)len;
}

/* The line's level at `t`, given that edge 0 is a frame's start bit at
 * `t0` and every buffered edge is at or after it. */
static bool level_at(const P2500Serial *s, unsigned long t0, unsigned long t) {
    unsigned long dt = t - t0;
    bool mark = false; /* edge 0 itself goes to SPACE */
    for (unsigned i = 0; i < s->edge_count; i++) {
        unsigned k = slot(s, i);
        if (s->edge_t[k] - t0 > dt) break;
        mark = s->edge_mark[k];
    }
    return mark;
}

/* Decode every frame whose stop bit has been reached by `now`. */
static void decode(P2500Serial *s, unsigned long now) {
    for (;;) {
        /* A frame starts on a MARK->SPACE edge; anything else at the head
         * is the tail of a frame already consumed, or line noise. */
        while (s->edge_count && s->edge_mark[slot(s, 0)])
            drop_edges(s, 1);
        if (!s->edge_count) return;

        unsigned long t0 = s->edge_t[slot(s, 0)];
        bool idle = (now - s->last_edge) > s->idle;
        if (s->period_n < PERIOD_CONFIDENT && !idle) return; /* wait for more edges */
        if (!s->period) {
            /* A single edge and then silence: no interval to measure. */
            s->framing_errors++;
            drop_edges(s, s->edge_count);
            return;
        }
        const unsigned long p = s->period;
        const unsigned long stop_at = (19u * p) / 2u; /* middle of the first stop bit */
        if (now - t0 <= stop_at) return;

        uint8_t byte = 0;
        for (unsigned bit = 0; bit < 8; bit++)
            if (level_at(s, t0, t0 + ((2u * bit + 3u) * p) / 2u)) byte |= (uint8_t)(1u << bit);
        bool stop_mark = level_at(s, t0, t0 + stop_at);

        /* Consume the frame: every edge up to the stop-bit sample. */
        unsigned n = 0;
        while (n < s->edge_count && s->edge_t[slot(s, n)] - t0 <= stop_at) n++;
        drop_edges(s, n);

        if (!stop_mark) {
            s->framing_errors++;
            if (s->verbose)
                p2500_logf(s->log, P2500_LOG_WARN, "serial",
                           "framing error: stop bit at SPACE (byte would be $%02X, bit period %lu T)",
                           byte, p);
            continue;
        }
        emit(s, byte);
    }
}

static void txd_edge(P2500Serial *s, bool mark, unsigned long now) {
    if (s->have_edge) {
        unsigned long dt = now - s->last_edge;
        if (dt <= s->idle && dt > 0) {
            if (!s->period || dt * 3u < s->period * 2u) {
                /* A shorter interval than the cluster we had: that one
                 * was a multiple of the bit period. Start again here. */
                s->period = dt;
                s->period_sum = dt;
                s->period_n = 1;
            } else if (dt * 2u <= s->period * 3u && s->period_n < 1000000u) {
                s->period_sum += dt;
                s->period_n++;
                s->period = s->period_sum / s->period_n;
            }
        }
    }
    s->have_edge = true;
    s->last_edge = now;

    if (s->edge_count == P2500_SERIAL_EDGES) {
        drop_edges(s, 1);
        s->edges_dropped++;
    }
    unsigned k = slot(s, s->edge_count);
    s->edge_t[k] = now;
    s->edge_mark[k] = mark;
    s->edge_count++;
}

static void close_beep(P2500Serial *s) {
    s->beep_active = false;
    s->beep_events++;
    unsigned long span = s->beep_last - s->beep_first;
    s->beep_last_ms = (unsigned long)((unsigned long long)span * 1000u / s->cpu_hz);
    s->beep_last_hz = 0;
    if (s->beep_burst_edges >= 4 && span) {
        /* Two edges per cycle. */
        s->beep_last_hz = (unsigned long)((unsigned long long)(s->beep_burst_edges - 1) *
                                          s->cpu_hz / (2ull * span));
        p2500_logf(s->log, P2500_LOG_INFO, "beeper",
                   "port $04 bit 5: tone, ~%lu Hz for %lu ms (%lu edges)",
                   s->beep_last_hz, s->beep_last_ms, s->beep_burst_edges);
    } else {
        p2500_logf(s->log, P2500_LOG_INFO, "beeper",
                   "port $04 bit 5: %lu edge(s), line left %s",
                   s->beep_burst_edges, s->beep_level ? "high" : "low");
    }
}

void p2500_serial_out(P2500Serial *s, uint8_t value, unsigned long now) {
    uint8_t changed = (uint8_t)(s->latch ^ value);
    s->latch = value;
    s->writes++;
    if (s->verbose)
        p2500_logf(s->log, P2500_LOG_TRACE, "port04", "OUT ($04) <- $%02X", value);

    if (changed & (1u << P2500_PORT04_BEEP_BIT)) {
        s->beep_level = (value >> P2500_PORT04_BEEP_BIT) & 1u;
        s->beep_edges++;
        if (s->beep_active && now - s->beep_last > s->idle) close_beep(s);
        if (!s->beep_active) {
            s->beep_active = true;
            s->beep_first = now;
            s->beep_burst_edges = 0;
        }
        s->beep_burst_edges++;
        s->beep_last = now;
    }

    if (changed & (1u << P2500_PORT04_TXD_BIT)) {
        s->txd_mark = !((value >> P2500_PORT04_TXD_BIT) & 1u);
        txd_edge(s, s->txd_mark, now);
    }
    decode(s, now);
}

void p2500_serial_poll(P2500Serial *s, unsigned long now) {
    if (s->beep_active && now - s->beep_last > s->idle) close_beep(s);
    if (s->edge_count) decode(s, now);
    else if (s->line_len && s->have_edge && now - s->last_edge > 2u * s->cpu_hz)
        flush_line(s); /* a prompt with no newline after it: show it after 2 s of quiet */
}

size_t p2500_serial_drain(const P2500Serial *s, unsigned long *seen,
                          uint8_t *buf, size_t n) {
    if (*seen > s->out_total) *seen = s->out_total;            /* rewound */
    if (s->out_total - *seen > P2500_SERIAL_OUT)
        *seen = s->out_total - P2500_SERIAL_OUT;                 /* overran */
    size_t got = 0;
    while (got < n && *seen < s->out_total) {
        buf[got++] = s->out[*seen % P2500_SERIAL_OUT];
        (*seen)++;
    }
    return got;
}
