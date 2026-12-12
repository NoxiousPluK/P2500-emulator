#ifndef P2500_MACHINE_H
#define P2500_MACHINE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "vendor/superzazu_z80/z80.h"
#include "fdc.h"
#include "cartridge.h"
#include "pio.h"
#include "dma.h"
#include "ctc.h"
#include "keyboard.h"
#include "serial.h"
#include "intctl.h"
#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * P2500 CPU-card machine model. Port $05 bank-switches the low 4KB between
 * the IPL EPROM and RAM: the EPROM image lives in its own
 * 4KB array and is selected on read only; writes to $0000-$0FFF always
 * land in the 64K RAM image, so the ROM's own RAM test (which banks the
 * EPROM out first) works without erasing it.
 *
 * Port dispatch, reverse-engineered from the ROM itself:
 *   $00-$03  Z80A-CTC, one channel per port (HWTEST V100) -
 *            not touched by the IPL, needed once CP/M's CBIOS starts
 *            bit-banging the keyboard/printer serial lines against it
 *   $04      CPU-card output latch: bit 7 serial/printer TXD (inverted),
 *            bit 5 the beeper line - see serial.h
 *   $06      keyboard byte (read-only, one whole byte per CTC channel-3
 *            strobe - see keyboard.h)
 *   $05      write: bank select - bit 3 EPROM out, bits 0-2 the
 *            $8000-$BFFF window (see P2500_BANK_VIDEO_MASK below)
 *            read:  serial input lines. Bit 7 is RXD, sampled once per bit
 *            cell by the CTC channel-1 receive ISR; bit 6 is the transmit
 *            handshake, which CBIOS reads as BUSY when high. See ctc.h.
 *   $08/$09  MC6845 CRTC (index/data)
 *   $0F      Cartridge slot (dongle / bootable-cartridge probe - SESAM is
 *            its best-documented use)
 *   $0A      video attribute latch (low nibble) and graphics mode (bit 6)
 *   $10/$11  Z80A-PIO data registers (Port A/B)
 *   $12/$13  Z80A-PIO control registers (Port A/B)
 *   $14/$15  uPD765 FDC (main status / data)
 *   $16      Z80A-DMA register-load stream
 */

#define P2500_RAM_SIZE 0x10000
#define P2500_EPROM_SIZE 0x1000

/* The video card carries its own DRAM bank, and the port $05 latch gates
 * $8000-$BFFF between it and main DRAM: bits 0-2 all clear selects video
 * DRAM, all set selects main DRAM.
 *
 * The four values ever written agree with that reading exactly:
 *   $07  bits 0-2 set   -> main DRAM, EPROM in    (IPL normal)
 *   $0F  bits 0-2 set   -> main DRAM, EPROM out   (CP/M normal, 617x/run)
 *   $00  bits 0-2 clear -> video DRAM, EPROM in   (IPL banner + VRAM clear)
 *   $08  bits 0-2 clear -> video DRAM, EPROM out  (CBIOS console output)
 *
 * Modelling the two as one array happened to work for the IPL and for CP/M,
 * because neither keeps anything it cares about at $8000-$BFFF. It does not
 * work for the UCSD p-System, which loads its bootstrap straight into that
 * range - so its "screen" was main RAM being rendered as if it were video. */
#define P2500_VRAM_SIZE 0x4000
#define P2500_VRAM_BASE 0x8000
#define P2500_BANK_VIDEO_MASK 0x07 /* all clear selects the video card's DRAM */

/* The video card's DRAM is 16K words x 12 bits, not a flat 16 KB byte bank.
 * Four independent facts agree:
 *
 *   - The card carries exactly 12 MB8116E (16 Kbit x 1) parts, i.e. 12
 *     one-bit planes 16K deep.
 *   - The $8000-$BFFF window is 16 KB, which is 16K addresses - one per
 *     word. Eight of the twelve planes are the byte the CPU sees.
 *   - The P2219 CP/M manual documents exactly four screen attributes:
 *     underline, reverse, flash and low intensity. Four planes, four
 *     attributes.
 *   - The same manual's graphics mode is 512x256 addressable dots, which is
 *     131,072 bits = exactly the 16 KB the eight character-code planes hold.
 *
 * So each cell is an 8-bit character code plus a 4-bit attribute nibble.
 *
 * The CPU does NOT address that nibble through memory. It writes it to
 * PORT $0A and the card latches it: a subsequent byte written into the
 * $8000-$BFFF window is stored as one 12-bit word, eight bits from the data
 * bus and four from the latch. Decoded from CBIOS's screen driver, which
 * builds the write as executable code and runs it - the 4-byte template at
 * $F454 is literally "LD A,<nibble> / OUT ($0A),A".
 *
 * That resolves several things at once: why port $05's six spare bits-0-2
 * combinations are never used, why a CGA-style char/attribute interleave
 * was ruled out by the traces, and what port $0A is. It had been written
 * off as a write-only "diagnostic/POST latch" because the IPL pokes it
 * twice during init - which is really the attribute latch being cleared
 * before anything is printed. */
#define P2500_VRAM_ATTR_MASK 0x0F

/* Z8400A (Z80A) at 4 MHz - confirmed from the real CPU card's silicon.
 * Everything time-based in this emulator is derived from this one number
 * and the CPU core's T-state counter; there are no independent timing
 * constants. */
#define P2500_CPU_HZ 4000000u

/* CTC channel 2's CLK/TRG source: a periodic external strobe that CBIOS's
 * channel-2 ISR turns into the 24-bit real-time tick counter at $F436 (see
 * ctc.h). WHAT ACTUALLY DRIVES IT IS NOT KNOWN - on a Philips machine the
 * two candidates are a 50 Hz mains-derived pulse and the video card's frame
 * rate, and both are 50 Hz, which is why that is the value used here. It is
 * an assumption, named in one place and pending hardware measurement;
 * nothing else in the model depends on it. */
#define P2500_CLOCK_TICK_HZ 50u

/* How often a queued --type byte is offered to CTC channel 3 (see
 * advance_keyboard_strobe in machine.c). This models the *user*, not the
 * keyboard: on real hardware a keypress that arrives before CBIOS has armed
 * channel 3 is simply lost, and the person presses the key again. Offering
 * a pending byte at a steady human-plausible rate reproduces that without
 * needing to know when the machine started listening. */
#define P2500_KEYSTROKE_HZ 100u

/* Which bits of port $05 read back as what. Bit 6 is the transmit
 * handshake, and its sense was read off CBIOS's transmit ISR rather than
 * assumed: $F5AD "IN A,($05) / BIT 6,A / JR Z,send" - so 0 lets a byte go
 * out and 1 holds it (until $F72D's timeout runs out). It reads 1 with
 * nothing attached, which is why the printer path sat silent until
 * something was attached to it (--serial-out). */
#define P2500_PORT05_RXD_BIT 7
#define P2500_PORT05_TX_BUSY_BIT 6

/* Which CTC channel each external strobe is wired to - see ctc.h for the
 * evidence behind each one. */
#define P2500_CTC_SERIAL_RX_CHANNEL 1
#define P2500_CTC_CLOCK_TICK_CHANNEL 2
#define P2500_CTC_KEYBOARD_CHANNEL 3

/* Which Z80A-PIO Port A bit the FDD card's uPD765 INT line is wired to -
 * not yet confirmed by hardware tracing, kept as a single
 * named constant so it can be flipped in one place. */
#define P2500_FDC_PIO_PORT P2500_PIO_PORT_A
#define P2500_FDC_PIO_BIT 0
/* PIO port B bit 2: the FDD card's uPD765 RESET line (see port $11's
 * handler in machine.c). Port B's other output bits (1, 3, 4, 6) are
 * still unidentified. */
#define P2500_FDC_PIO_B_RESET 0x04

typedef struct {
    z80 cpu;
    uint8_t ram[P2500_RAM_SIZE];
    uint8_t eprom[P2500_EPROM_SIZE];
    uint8_t charrom[0x1000]; /* video card's character generator, see video.h */
    uint8_t vram[P2500_VRAM_SIZE]; /* the video card's own DRAM, see above */
    uint8_t vram_attr[P2500_VRAM_SIZE]; /* 4-bit attribute plane; see above */
    uint8_t attr_latch;   /* port $0A: the nibble the next video write stores */
    uint8_t port0a_latch; /* the whole byte, bit 6 is used by ESC 3 */
    unsigned long attr_writes; /* video writes made with a non-zero nibble */
    uint8_t bank; /* last value written to port $05 */
    unsigned long unknown_bank_writes; /* OUT ($05) values we cannot decode */
    /* Ports this emulator has no model for. Counted unconditionally, not
     * just under --verbose-io, so an unhandled port shows up rather than
     * being a silent drop. The exit report prints any that are non-zero. */
    unsigned long unhandled_out[256];
    unsigned long unhandled_in[256];

    P2500Fdc fdc;
    P2500Cartridge cartridge;
    P2500Pio pio;
    P2500Dma dma;
    P2500Ctc ctc;
    P2500Keyboard keyboard;
    P2500Serial serial;

    /* MC6845 CRTC: 18 8-bit registers R0-R17, selected by $08, read/written
     * via $09. It really is 18, not 16: masking the index to
     * 4 bits aliased R16/R17, the light-pen registers, onto R0/R1, the
     * horizontal total and displayed counts that the geometry depends on. */
    uint8_t crtc_regs[18];
    uint8_t crtc_index;

    /* IM2 daisy chain. `int_offered` is the source whose
     * vector is currently sitting in the CPU core's single pending slot, or
     * -1; the core clearing int_pending is how we learn it was taken. */
    P2500IntCtl intctl;
    int int_offered;

    /* Serial input lines read back on port $05. RXD idles high (MARK).
     * `serial_device_ready` is whether something is attached to the
     * transmit side and accepting: false (the default, nothing plugged in)
     * reads bit 6 as 1, BUSY, and CBIOS holds its output. */
    bool serial_rxd;
    bool serial_device_ready;

    /* CTC channel 2's assumed 50 Hz strobe (see P2500_CLOCK_TICK_HZ). */
    uint32_t clock_strobe_phase;
    bool clock_strobe_level;

    /* CTC channel 3's keyboard "byte ready" strobe. */
    uint32_t keyboard_strobe_phase;

    bool verbose_unknown_ports;
    unsigned long total_instructions;

    /* The one diagnostics sink. Every device holds a pointer to it, so
     * installing a front-end's logger is a single assignment - see
     * p2500_set_log(). Note this makes P2500Machine non-relocatable, as
     * fdc.ram and fdc.dma already did. */
    P2500Log log;
} P2500Machine;

void p2500_init(P2500Machine *m);

/* Install (or with NULL, remove) the diagnostics sink every device writes
 * through. Survives p2500_reset(), like the ROM images and mounted disks. */
void p2500_set_log(P2500Machine *m, P2500LogFn fn, void *userdata);

/* Power-cycle the machine while KEEPING everything a front-end attached:
 * the boot EPROM and character ROM images, the mounted disk, the cartridge
 * stream and any scripted keystrokes. Everything else - CPU,
 * RAM, video memory, every device, every counter - is cleared.
 *
 * Implemented as "copy the attachments aside, p2500_init(), put them back",
 * which fails safe as the struct grows: a field added later is cleared by
 * default, and only what is explicitly listed here survives. */
void p2500_reset(P2500Machine *m);

/* Everything a FRONT END attached, as opposed to anything the machine
 * itself computed: mounted media, the cartridge stream, scripted
 * keystrokes, the diagnostics sink and the verbose switches.
 *
 * It exists because two operations overwrite the whole struct and neither
 * may take these with it - p2500_reset(), which clears the machine but
 * keeps the disk in the drive, and a history rewind (core/history.h),
 * which must not resurrect a pointer the front end has since freed. One
 * list in one place, so a field added to it cannot be remembered by one
 * caller and forgotten by the other.
 *
 * The ROM images are not here: they are arrays inside the struct, so a
 * wholesale copy carries them, and p2500_reset() - which zeroes - keeps
 * them aside itself. */
typedef struct {
    const uint8_t *disk[P2500_FDC_MAX_DRIVES];
    uint8_t *disk_rw[P2500_FDC_MAX_DRIVES];
    size_t disk_size[P2500_FDC_MAX_DRIVES];
    /* Carried for the same reason as the pointers: a reset does not put
     * written sectors back, and a rewind must not make the front end
     * believe an image it has already modified is still clean. */
    unsigned long sectors_written[P2500_FDC_MAX_DRIVES];
    const uint8_t *cartridge;
    size_t cartridge_len;
    const uint8_t *keys;
    size_t keys_len;
    const unsigned long *release_at;
    bool verbose_unknown_ports;
    bool fdc_verbose;
    bool serial_verbose;
    bool serial_log_decoded;
    bool serial_device_ready; /* a device plugged into the serial port */
    P2500Log log;
} P2500Attachments;

void p2500_attachments_save(const P2500Machine *m, P2500Attachments *a);
void p2500_attachments_restore(P2500Machine *m, const P2500Attachments *a);

/* T-states in one 50 Hz field. The machine's own clock strobe and a
 * front-end's frame boundary are the same event, so a GUI paces itself by
 * running one of these per presented frame. */
#define P2500_TSTATES_PER_FRAME (P2500_CPU_HZ / P2500_CLOCK_TICK_HZ)

/* Step until the CPU's T-state counter has advanced by at least `tstates`.
 * Returns the number of instructions executed. Shared by both front-ends so
 * pacing is identical whoever drives it. */
unsigned long p2500_run_tstates(P2500Machine *m, unsigned long tstates);
bool p2500_load_rom(P2500Machine *m, const char *path);
bool p2500_load_charrom(P2500Machine *m, const char *path);
void p2500_step(P2500Machine *m);
/* Bank-aware read of `addr`, matching what the CPU core itself would see -
 * for diagnostics that want to look at low memory without a live z80. */
uint8_t p2500_peek(const P2500Machine *m, uint16_t addr);
/* True while port $05's latch maps the video card's DRAM into
 * $8000-$BFFF instead of main DRAM. */
bool p2500_video_window_selected(const P2500Machine *m);

/* True for any port-$05 value this emulator cannot account for. Bits 0-2
 * select the $8000-$BFFF window and only "all set" (main DRAM) and "all
 * clear" (video DRAM) have ever been observed; the other six combinations
 * are unaccounted for (the attribute plane turned out to be reached
 * through port $0A instead). Such a write is routed to main DRAM, which
 * would be silently wrong - so it is counted and logged instead. */
bool p2500_bank_is_unknown(const P2500Machine *m);

#ifdef __cplusplus
}
#endif

#endif
