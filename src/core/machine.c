#include "machine.h"
#include <stdio.h>
#include <string.h>

/* Port $05 bank latch, bit 3: set (as in $0F) banks the EPROM out and
 * exposes RAM at $0000-$0FFF instead; clear (as in $07, $00) exposes the
 * EPROM. */
#define P2500_BANK_RAM_LOW_BIT 0x08

bool p2500_video_window_selected(const P2500Machine *m) {
    return (m->bank & P2500_BANK_VIDEO_MASK) == 0;
}

bool p2500_bank_is_unknown(const P2500Machine *m) {
    uint8_t sel = m->bank & P2500_BANK_VIDEO_MASK;
    return sel != 0 && sel != P2500_BANK_VIDEO_MASK;
}

uint8_t p2500_peek(const P2500Machine *m, uint16_t addr) {
    if (addr < P2500_EPROM_SIZE && (m->bank & P2500_BANK_RAM_LOW_BIT) == 0)
        return m->eprom[addr];
    if (addr >= P2500_VRAM_BASE && addr < P2500_VRAM_BASE + P2500_VRAM_SIZE &&
        p2500_video_window_selected(m))
        return m->vram[addr - P2500_VRAM_BASE];
    return m->ram[addr];
}

static uint8_t mem_read(void *userdata, uint16_t addr) {
    P2500Machine *m = (P2500Machine *)userdata;
    return p2500_peek(m, addr);
}

static void mem_write(void *userdata, uint16_t addr, uint8_t value) {
    P2500Machine *m = (P2500Machine *)userdata;
    /* Writes to $0000-$0FFF always land in RAM - the EPROM is read-only and
     * selected on read only, which is what lets the ROM's own RAM test run
     * over its own address range without erasing itself. */
    if (addr >= P2500_VRAM_BASE && addr < P2500_VRAM_BASE + P2500_VRAM_SIZE &&
        p2500_video_window_selected(m)) {
        m->vram[addr - P2500_VRAM_BASE] = value;
        /* One 12-bit word: the byte from the CPU, the nibble from the latch. */
        m->vram_attr[addr - P2500_VRAM_BASE] = m->attr_latch;
        if (m->attr_latch) m->attr_writes++;
        return;
    }
    m->ram[addr] = value;
}

/* IM2 CALLs the word stored at (I<<8)|vector - here that word is usually
 * the address of a small fixed "JP nn" trampoline (e.g. $FE04/$FE07 for
 * the IPL's own table at page $FE), whose *operand* is the real,
 * sometimes runtime-patched destination.
 *
 * The table page is NOT a fixed constant: the IPL sets I=$FE, but once
 * control passes into CP/M's own CBIOS, it sets up its own IM2 table at
 * I=$FF instead. So this reads I live off the CPU on every delivery instead
 * of assuming one program's choice of page.
 *
 * The only remaining gate: I must be genuinely initialized
 * to *some* real table page, not the z80 core's power-on reset value of
 * $00. Until whichever program is running executes "LD A,nn / LD I,A",
 * I is still $00, so (I<<8)|vector points into whatever happens to be at
 * the very start of RAM - the reset vector table, in-progress boot code,
 * etc. Delivering there hijacks flow into memory that was never meant to
 * be an interrupt handler at all.
 *
 * Interrupts only fire from real, edge-triggered hardware conditions
 * (pio.c's evaluate_interrupt, dma.c's command completion); if a target
 * still looks wrong it means an upstream model is wrong, not something to
 * paper over here. */
static bool resolve_im2_target(P2500Machine *m, uint8_t vector, uint16_t *call_target_out,
                                uint16_t *final_dest_out) {
    *call_target_out = 0;
    *final_dest_out = 0;
    if (m->cpu.i == 0x00) return false;
    uint16_t slot_addr = (uint16_t)((m->cpu.i << 8) | vector);
    uint16_t call_target = (uint16_t)(p2500_peek(m, slot_addr) |
                                      (p2500_peek(m, (uint16_t)(slot_addr + 1)) << 8));
    uint16_t final_dest = call_target;
    if (p2500_peek(m, call_target) == 0xC3) { /* JP nn */
        final_dest = (uint16_t)(p2500_peek(m, (uint16_t)(call_target + 1)) |
                                 (p2500_peek(m, (uint16_t)(call_target + 2)) << 8));
    }
    *call_target_out = call_target;
    *final_dest_out = final_dest;
    return true;
}

/* The uPD765's own INT line doesn't drive the CPU directly - it's wired
 * into a Z80A-PIO input bit, and the PIO decides whether that
 * becomes a CPU interrupt. `fdc.int_line` is the real, held pin level;
 * p2500_step() samples it into the PIO input bit every step,
 * so both interrupt-driven delivery (PIO fires on the false->true edge)
 * and direct polling (e.g. the ROM's own "IN A,($10)/RRA" at $0832) see
 * the same level a real driver would. This callback is just an edge log. */
static void fdc_interrupt_trampoline(void *userdata) {
    (void)userdata;
}

static void log_request(P2500Machine *m, int source, uint8_t vector) {
    if (!m->intctl.verbose) return;
    uint16_t call_target, final_dest;
    if (resolve_im2_target(m, vector, &call_target, &final_dest))
        p2500_logf(&m->log, P2500_LOG_TRACE, "irq", "%s requests vector=$%02X at PC=$%04X IFF1=%d "
                           "(-> $%04X -> $%04X)",
                   p2500_intctl_name(source), vector, m->cpu.pc, m->cpu.iff1,
                   call_target, final_dest);
    else
        p2500_logf(&m->log, P2500_LOG_WARN, "irq", "%s requests vector=$%02X at PC=$%04X - I=$%02X is not yet "
                           "a real table page, holding",
                   p2500_intctl_name(source), vector, m->cpu.pc, m->cpu.i);
}

/* Every peripheral routes its interrupt request through the daisy chain in
 * intctl.c, instead of calling z80_gen_int() directly. A request is *held*
 * until the CPU acknowledges it, so two devices asking in the same
 * instruction cannot overwrite each other. p2500_step() below does the
 * arbitration. */
static void ctc_interrupt_trampoline(void *userdata, int channel, uint8_t vector) {
    P2500Machine *m = (P2500Machine *)userdata;
    int source = P2500_INT_CTC0 + channel;
    log_request(m, source, vector);
    p2500_intctl_request(&m->intctl, source, vector);
}

static void ctc_reset_trampoline(void *userdata, int channel) {
    P2500Machine *m = (P2500Machine *)userdata;
    p2500_intctl_reset_source(&m->intctl, P2500_INT_CTC0 + channel);
}

static void pio_interrupt_trampoline(void *userdata, uint8_t vector) {
    P2500Machine *m = (P2500Machine *)userdata;
    /* pio.c fires per port, but its callback predates needing to know
     * which; port A is the only one this machine arms interrupts on (the
     * FDC INT line) and port B's I/O mask makes it inputs
     * only. Distinguish on the vector, which the two ports program
     * separately. */
    int source = (m->pio.vector_set[P2500_PIO_PORT_B] &&
                  vector == m->pio.vector[P2500_PIO_PORT_B])
                     ? P2500_INT_PIO_B : P2500_INT_PIO_A;
    log_request(m, source, vector);
    p2500_intctl_request(&m->intctl, source, vector);
}

static void pio_reset_trampoline(void *userdata, int port) {
    P2500Machine *m = (P2500Machine *)userdata;
    p2500_intctl_reset_source(&m->intctl,
        port == P2500_PIO_PORT_B ? P2500_INT_PIO_B : P2500_INT_PIO_A);
}

static void dma_interrupt_trampoline(void *userdata, uint8_t vector) {
    P2500Machine *m = (P2500Machine *)userdata;
    log_request(m, P2500_INT_DMA, vector);
    p2500_intctl_request(&m->intctl, P2500_INT_DMA, vector);
}

static void dma_reset_trampoline(void *userdata) {
    P2500Machine *m = (P2500Machine *)userdata;
    p2500_intctl_reset_source(&m->intctl, P2500_INT_DMA);
}

/* RETI, snooped off the CPU core (see the local addition in
 * vendor/superzazu_z80/z80.c): the highest-priority device currently under
 * service releases its hold on the chain. */
static void cpu_reti_trampoline(z80 *cpu) {
    P2500Machine *m = (P2500Machine *)cpu->userdata;
    p2500_intctl_reti(&m->intctl);
}

static uint8_t port_in(z80 *cpu, uint8_t port) {
    P2500Machine *m = (P2500Machine *)cpu->userdata;
    switch (port) {
    case 0x00: case 0x01: case 0x02: case 0x03:
        return p2500_ctc_read(&m->ctc, port);
    case 0x05: {
        /* Serial input lines. CBIOS's CTC channel-1 receive
         * ISR samples bit 7 once per bit cell ($F6A9: IN A,($05) / RLA),
         * and its channel-0 transmit ISR sends only while bit 6 reads 0
         * ($F5AD: IN A,($05) / BIT 6,A / JR Z). Everything else reads back
         * as a pulled-up 1 until something is traced reading it. */
        uint8_t v = 0xFF;
        if (!m->serial_rxd) v &= (uint8_t)~(1u << P2500_PORT05_RXD_BIT);
        if (m->serial_device_ready) v &= (uint8_t)~(1u << P2500_PORT05_TX_BUSY_BIT);
        return v;
    }
    case 0x06:
        return p2500_keyboard_in(&m->keyboard);
    case 0x09:
        /* On a real MC6845 only R14-R17 can be read back: R0-R13 are
         * write-only and reading them returns nothing meaningful. The card
         * carries a genuine Motorola MC6845P, so apply the datasheet
         * behaviour rather than handing back our own stored copy. R14/R15
         * (cursor) and R16/R17 (light pen) are 14-bit pairs, so the high
         * byte of each carries only 6 bits. */
        switch (m->crtc_index) {
        case 14: case 16:
            return m->crtc_regs[m->crtc_index] & 0x3F;
        case 15: case 17:
            return m->crtc_regs[m->crtc_index];
        default:
            return 0x00;
        }
    case 0x0F:
        return p2500_cartridge_in(&m->cartridge);
    case 0x10:
        return p2500_pio_read_data(&m->pio, P2500_PIO_PORT_A);
    case 0x11:
        return p2500_pio_read_data(&m->pio, P2500_PIO_PORT_B);
    case 0x14:
        return p2500_fdc_read_status(&m->fdc);
    case 0x15:
        return p2500_fdc_read_data(&m->fdc);
    default:
        m->unhandled_in[port]++;
        if (m->verbose_unknown_ports)
            p2500_logf(&m->log, P2500_LOG_WARN, "io", "unhandled IN ($%02X)", port);
        return 0xFF;
    }
}

static void port_out(z80 *cpu, uint8_t port, uint8_t value) {
    P2500Machine *m = (P2500Machine *)cpu->userdata;
    switch (port) {
    case 0x00: case 0x01: case 0x02: case 0x03:
        p2500_ctc_write(&m->ctc, port, value);
        break;
    case 0x04:
        p2500_serial_out(&m->serial, value, m->cpu.cyc);
        break;
    case 0x05:
        m->bank = value;
        if (p2500_bank_is_unknown(m)) {
            /* Never seen in any traced run or anywhere in the disk corpus.
             * If this ever fires, it is the single best lead on how the CPU
             * reaches the video card's attribute plane. */
            m->unknown_bank_writes++;
            p2500_logf(&m->log, P2500_LOG_TRACE, "bank", "OUT ($05) <- $%02X selects an unknown $8000-$BFFF "
                       "window (bits 0-2 = %u); routed to main DRAM.",
                       value, (unsigned)(value & P2500_BANK_VIDEO_MASK));
        } else if (m->verbose_unknown_ports) {
            p2500_logf(&m->log, P2500_LOG_TRACE, "io", "OUT ($05) <- $%02X (bank select)", value);
        }
        break;
    case 0x08:
        m->crtc_index = value;
        break;
    case 0x09:
        if (m->crtc_index < 18) m->crtc_regs[m->crtc_index] = value;
        else if (m->verbose_unknown_ports)
            p2500_logf(&m->log, P2500_LOG_WARN, "crtc", "write $%02X to nonexistent register R%u ignored",
                       value, m->crtc_index);
        break;
    case 0x0F:
        p2500_cartridge_out(&m->cartridge, value);
        break;
    case 0x10:
        p2500_pio_write_data(&m->pio, P2500_PIO_PORT_A, value);
        break;
    case 0x11: {
        /* PIO port B bit 2 is the FDD card's uPD765 RESET line. Both
         * drivers pulse it the same way before touching the controller:
         * the IPL at $0AE5 ("LD A,$46 / OUT ($11) / LD A,$42 / OUT ($11)"
         * followed by a settle delay), and the disk driver in P25K_G's
         * PBIOS at $FA1A ($56 -> $52, then "IN A,($14) / CP $80" to
         * confirm the controller came back idle). It is PBIOS and not
         * CBIOS on both bootable generations: neither one's CBIOS
         * contains a single port access. A release of that line is what
         * re-arms the uPD765's unsolicited post-reset attention
         * interrupt - see p2500_fdc_reset_line_released. */
        uint8_t prev = m->pio.output_latch[P2500_PIO_PORT_B];
        p2500_pio_write_data(&m->pio, P2500_PIO_PORT_B, value);
        if ((prev & P2500_FDC_PIO_B_RESET) && !(value & P2500_FDC_PIO_B_RESET))
            p2500_fdc_reset_line_released(&m->fdc);
        break;
    }
    case 0x12: {
        /* While the post-reset interrupt budget lasts (two per release of
         * the RESET line - see port $11 above and
         * p2500_fdc_raise_startup_interrupt's doc comment), arming PIO
         * port A (the FDC's INT line) interrupts stands in for the real
         * uPD765's post-reset unsolicited interrupts.
         *
         * Delivered as a one-shot pulse here, deliberately NOT via
         * fdc->int_line's normal held-level path: that path assumes
         * whatever ISR runs will read a SENSE INTERRUPT STATUS result to
         * clear it, which is true for the first synthetic interrupt's
         * handler but not the second's (confirmed by tracing both ISRs) -
         * holding the level for a consumer that never
         * clears it left it stuck asserted, spuriously re-firing the next
         * time PIO interrupts happened to be re-armed for something else
         * entirely. A synthetic "the interrupt was already pending"
         * event is inherently one-shot: pulse it and move on. */
        bool was_enabled = m->pio.int_enabled[P2500_FDC_PIO_PORT];
        p2500_pio_write_control(&m->pio, P2500_PIO_PORT_A, value);
        if (!was_enabled && m->pio.int_enabled[P2500_FDC_PIO_PORT] &&
            p2500_fdc_raise_startup_interrupt(&m->fdc)) {
            p2500_pio_set_input_bit(&m->pio, P2500_FDC_PIO_PORT, P2500_FDC_PIO_BIT, true);
            p2500_pio_set_input_bit(&m->pio, P2500_FDC_PIO_PORT, P2500_FDC_PIO_BIT, false);
            m->fdc.int_line = false;
        }
        break;
    }
    case 0x13:
        p2500_pio_write_control(&m->pio, P2500_PIO_PORT_B, value);
        break;
    case 0x15:
        p2500_fdc_write_data(&m->fdc, value);
        break;
    case 0x16:
        p2500_dma_write(&m->dma, value);
        break;
    case 0x0A:
        /* The video card's attribute latch. The low nibble is
         * the 4-bit attribute every subsequent write into the video window
         * stores alongside the character code. CBIOS's ESC 0 handler reaches
         * this port through generated code: the template at $F454 is
         * "LD A,<nibble> / OUT ($0A),A". Bit 6 is set by ESC 3 and is not
         * an attribute - keep the whole byte so it can be studied. */
        m->port0a_latch = value;
        m->attr_latch = value & P2500_VRAM_ATTR_MASK;
        if (m->verbose_unknown_ports)
            p2500_logf(&m->log, P2500_LOG_TRACE, "video", "OUT ($0A) <- $%02X: attribute nibble now $%X",
                       value, m->attr_latch);
        break;
    default:
        m->unhandled_out[port]++;
        if (m->verbose_unknown_ports)
            p2500_logf(&m->log, P2500_LOG_WARN, "io", "unhandled OUT ($%02X) <- $%02X", port, value);
        break;
    }
}

void p2500_init(P2500Machine *m) {
    memset(m, 0, sizeof(*m));
    z80_init(&m->cpu);
    m->cpu.read_byte = mem_read;
    m->cpu.write_byte = mem_write;
    m->cpu.port_in = port_in;
    m->cpu.port_out = port_out;
    m->cpu.userdata = m;
    m->cpu.on_reti = cpu_reti_trampoline;

    p2500_intctl_init(&m->intctl);
    m->int_offered = -1;
    m->serial_rxd = true;      /* idle mark - nothing plugged into the serial port */
    m->serial_device_ready = false; /* nothing attached: bit 6 reads BUSY */

    p2500_cartridge_init(&m->cartridge, NULL, 0);

    p2500_fdc_init(&m->fdc, NULL, 0);
    m->fdc.on_interrupt = fdc_interrupt_trampoline;
    m->fdc.interrupt_userdata = m;
    m->fdc.ram = m->ram;
    m->fdc.dma = &m->dma;

    p2500_pio_init(&m->pio);
    m->pio.on_interrupt = pio_interrupt_trampoline;
    m->pio.on_int_reset = pio_reset_trampoline;
    m->pio.interrupt_userdata = m;

    p2500_dma_init(&m->dma);
    m->dma.on_interrupt = dma_interrupt_trampoline;
    m->dma.on_int_reset = dma_reset_trampoline;
    m->dma.interrupt_userdata = m;

    p2500_ctc_init(&m->ctc);
    m->ctc.on_interrupt = ctc_interrupt_trampoline;
    m->ctc.on_reset = ctc_reset_trampoline;
    m->ctc.interrupt_userdata = m;

    p2500_keyboard_init(&m->keyboard, NULL, 0);
    p2500_serial_init(&m->serial, P2500_CPU_HZ);

    /* Every device writes its diagnostics through the machine's one sink.
     * Pointed here rather than copied so p2500_set_log()
     * stays a single assignment; it is why P2500Machine must not be moved
     * after init, as m->fdc.ram already required. */
    m->intctl.log = &m->log;
    m->fdc.log = &m->log;
    m->pio.log = &m->log;
    m->dma.log = &m->log;
    m->ctc.log = &m->log;
    m->keyboard.log = &m->log;
    m->serial.log = &m->log;
    m->cartridge.log = &m->log;

    m->bank = 0x07; /* EPROM visible at $0000-$0FFF, as at power-on */
    m->verbose_unknown_ports = false;
}

bool p2500_load_rom(P2500Machine *m, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(m->eprom, 1, P2500_EPROM_SIZE, f);
    fclose(f);
    return n == P2500_EPROM_SIZE;
}

void p2500_attachments_save(const P2500Machine *m, P2500Attachments *a) {
    for (int d = 0; d < P2500_FDC_MAX_DRIVES; d++) {
        a->disk[d] = m->fdc.disk[d];
        a->disk_rw[d] = m->fdc.disk_rw[d];
        a->disk_size[d] = m->fdc.disk_size[d];
        a->sectors_written[d] = m->fdc.sectors_written[d];
    }
    a->cartridge = m->cartridge.stream;
    a->cartridge_len = m->cartridge.stream_len;
    a->keys = m->keyboard.queue;
    a->keys_len = m->keyboard.queue_len;
    a->release_at = m->keyboard.release_at;
    a->verbose_unknown_ports = m->verbose_unknown_ports;
    a->fdc_verbose = m->fdc.verbose;
    a->serial_verbose = m->serial.verbose;
    a->serial_log_decoded = m->serial.log_decoded;
    a->serial_device_ready = m->serial_device_ready;
    a->log = m->log;
}

void p2500_attachments_restore(P2500Machine *m, const P2500Attachments *a) {
    for (int d = 0; d < P2500_FDC_MAX_DRIVES; d++) {
        m->fdc.disk[d] = a->disk[d];
        m->fdc.disk_rw[d] = a->disk_rw[d];
        m->fdc.disk_size[d] = a->disk_size[d];
        m->fdc.sectors_written[d] = a->sectors_written[d];
    }
    m->cartridge.stream = a->cartridge;
    m->cartridge.stream_len = a->cartridge_len;
    m->keyboard.queue = a->keys;
    m->keyboard.queue_len = a->keys_len;
    m->keyboard.release_at = a->release_at;
    m->verbose_unknown_ports = a->verbose_unknown_ports;
    m->fdc.verbose = a->fdc_verbose;
    m->serial.verbose = a->serial_verbose;
    m->serial.log_decoded = a->serial_log_decoded;
    m->serial_device_ready = a->serial_device_ready;
    m->log = a->log;
}

void p2500_reset(P2500Machine *m) {
    uint8_t eprom[P2500_EPROM_SIZE];
    uint8_t charrom[sizeof m->charrom];
    memcpy(eprom, m->eprom, sizeof eprom);
    memcpy(charrom, m->charrom, sizeof charrom);

    P2500Attachments att;
    p2500_attachments_save(m, &att);

    p2500_init(m);
    p2500_attachments_restore(m, &att);

    memcpy(m->eprom, eprom, sizeof eprom);
    memcpy(m->charrom, charrom, sizeof charrom);
}

void p2500_set_log(P2500Machine *m, P2500LogFn fn, void *userdata) {
    m->log.fn = fn;
    m->log.userdata = userdata;
}

unsigned long p2500_run_tstates(P2500Machine *m, unsigned long tstates) {
    const unsigned long start = m->cpu.cyc;
    unsigned long steps = 0;
    while (m->cpu.cyc - start < tstates) {
        p2500_step(m);
        steps++;
    }
    return steps;
}

bool p2500_load_charrom(P2500Machine *m, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(m->charrom, 1, sizeof(m->charrom), f);
    fclose(f);
    return n == sizeof(m->charrom);
}

/* CTC channel 2's CLK/TRG: a square wave at P2500_CLOCK_TICK_HZ, derived
 * from the same T-state count everything else uses. CBIOS programs the
 * channel for the rising edge ($D5), so one full period is one tick. */
static void advance_clock_strobe(P2500Machine *m, uint32_t tstates) {
    const uint32_t half_period = P2500_CPU_HZ / (2u * P2500_CLOCK_TICK_HZ);
    m->clock_strobe_phase += tstates;
    while (m->clock_strobe_phase >= half_period) {
        m->clock_strobe_phase -= half_period;
        m->clock_strobe_level = !m->clock_strobe_level;
        p2500_ctc_set_clk_trg(&m->ctc, P2500_CTC_CLOCK_TICK_CHANNEL, m->clock_strobe_level);
    }
}

/* CTC channel 3's CLK/TRG: the keyboard controller's "byte ready" strobe -
 * one falling edge per byte offered, at P2500_KEYSTROKE_HZ. Channel 3's
 * ISR ($ED2D) then reads that whole byte off port $06.
 *
 * This replaces the old `channel3_rx_ready` flag, which had the right idea
 * - only strobe when a byte really is waiting - but hung it off a channel-0
 * ZC/TO pulse that has nothing to do with the keyboard, via a chain that
 * does not exist (see ctc.h). */
static void advance_keyboard_strobe(P2500Machine *m, uint32_t tstates) {
    const uint32_t interval = P2500_CPU_HZ / P2500_KEYSTROKE_HZ;
    if (!p2500_keyboard_byte_waiting(&m->keyboard, m->cpu.cyc)) {
        m->keyboard_strobe_phase = 0;
        return;
    }
    m->keyboard_strobe_phase += tstates;
    if (m->keyboard_strobe_phase < interval) return;
    m->keyboard_strobe_phase -= interval;
    p2500_ctc_set_clk_trg(&m->ctc, P2500_CTC_KEYBOARD_CHANNEL, true);
    p2500_ctc_set_clk_trg(&m->ctc, P2500_CTC_KEYBOARD_CHANNEL, false);
}

void p2500_step(P2500Machine *m) {
    unsigned long cyc_before = m->cpu.cyc;
    z80_step(&m->cpu);
    uint32_t elapsed = (uint32_t)(m->cpu.cyc - cyc_before);

    /* Did the core take the vector we offered? z80_step() runs the
     * instruction and then process_interrupts(), which clears int_pending
     * exactly when it accepts one. If it is still set, the CPU had
     * interrupts disabled and the device is still holding /INT - which is
     * the whole point of the chain. */
    if (m->int_offered >= 0 && !m->cpu.int_pending) {
        p2500_intctl_acknowledge(&m->intctl, m->int_offered);
        m->int_offered = -1;
    }

    p2500_pio_set_input_bit(&m->pio, P2500_FDC_PIO_PORT, P2500_FDC_PIO_BIT, m->fdc.int_line);
    p2500_ctc_tick(&m->ctc, elapsed);
    p2500_ctc_set_clk_trg(&m->ctc, P2500_CTC_SERIAL_RX_CHANNEL, m->serial_rxd);
    advance_clock_strobe(m, elapsed);
    advance_keyboard_strobe(m, elapsed);
    p2500_serial_poll(&m->serial, m->cpu.cyc);

    /* Offer the chain's winner to the core. Re-offer if a higher-priority
     * device has since asked, or withdraw if the offered one gave up: the
     * core's single slot is the bus, and only one device drives it. */
    int winner = (m->cpu.i == 0x00) ? -1 : p2500_intctl_pending(&m->intctl);
    if (winner != m->int_offered) {
        if (winner >= 0) {
            z80_gen_int(&m->cpu, m->intctl.vector[winner]);
        } else {
            m->cpu.int_pending = 0;
        }
        m->int_offered = winner;
    }

    m->total_instructions++;
}
