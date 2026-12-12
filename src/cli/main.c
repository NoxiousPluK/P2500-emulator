/* clock_gettime/nanosleep, for --speed and the host-speed report. The core
 * itself stays plain C11 with no POSIX dependency; this is the harness. */
#define _POSIX_C_SOURCE 200809L

#include "core/machine.h"
#include "core/debug.h"
#include "core/sysinfo.h"
#include "core/history.h"
#include "core/video.h"
#include "core/version.h"
#include <ctype.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

typedef struct {
    uint16_t addr;
    const char *name;
    int hit_count;
    int gated_count; /* hits at this PC where the byte there didn't match - not counted */
    bool gate_from_rom; /* fill `expected` from the loaded ROM/EPROM once it's known */
    int expected;    /* -1 = no known byte, just require nonzero; else the exact byte */
} Landmark;

/* A landmark should only count if the byte(s) actually there
 * match what the ROM/sector is supposed to contain, not just "PC happened
 * to equal this address" - a bare PC match can report hits from a NOP walk
 * through zeroed RAM. ROM-resident
 * addresses get their expected byte read straight out of the loaded EPROM
 * at startup (gate_from_rom); the boot sector's first bytes are known
 * statically from disk (`00 00 FB 11 30 10 CD 03 00 ...` at
 * $1000). Addresses whose real content isn't known yet ($4A00, the
 * runtime-built $FEC9 trampoline) fall back to "byte must be nonzero",
 * which is weaker but still catches the zeroed-RAM NOP-walk case. */
static Landmark landmarks[] = {
    {0x0000, "reset vector", 0, 0, true, 0},
    {0x0100, "cold boot entry", 0, 0, true, 0},
    {0x0003, "$0003 dispatch vector", 0, 0, true, 0},
    {0x043E, "$0422 table ID=0 handler (drive prep)", 0, 0, true, 0},
    {0x1000, "sector-0 entry (sub_0333h JP $1000)", 0, 0, false, 0x00},
    {0x1002, "sector0: EI", 0, 0, false, 0xFB},
    {0x1003, "sector0: LD DE,$1030", 0, 0, false, 0x11},
    {0x1006, "sector0: CALL $0003", 0, 0, false, 0xCD},
    {0x059C, "$0422 table ID=4 handler (real READ DATA)", 0, 0, true, 0},
    {0x4A00, "sector-0's own JP target - Phase 1 success", 0, 0, false, -1},
    {0x03E3, "ISR prologue #1", 0, 0, true, 0},
    {0x0752, "ISR prologue #2 (sets $FED5)", 0, 0, true, 0},
    {0x06C6, "busy-wait on $FED5", 0, 0, true, 0},
    {0xFEC9, "dynamic trampoline target", 0, 0, false, -1},
};
#define NUM_LANDMARKS (sizeof(landmarks) / sizeof(landmarks[0]))

/* Fill in `expected` for gate_from_rom landmarks from the just-loaded ROM.
 * Must run after p2500_load_rom() and before the disk is loaded, while
 * m.bank still selects the EPROM at $0000-$0FFF (true at reset). */
static void resolve_rom_landmarks(const P2500Machine *m) {
    for (size_t i = 0; i < NUM_LANDMARKS; i++) {
        if (landmarks[i].gate_from_rom)
            landmarks[i].expected = p2500_peek(m, landmarks[i].addr);
    }
}

static void check_landmarks(const P2500Machine *m, uint16_t pc, unsigned long step) {
    for (size_t i = 0; i < NUM_LANDMARKS; i++) {
        if (landmarks[i].addr != pc) continue;
        uint8_t byte = p2500_peek(m, pc);
        bool matches = landmarks[i].expected < 0 ? byte != 0x00
                                                  : byte == (uint8_t)landmarks[i].expected;
        if (!matches) {
            /* Only interesting while the landmark has never legitimately
               hit. Once it has, a mismatch just means the address has been
               reused - which is correct behaviour for $1000's boot sector
               once CP/M owns that memory. */
            if (landmarks[i].hit_count == 0) landmarks[i].gated_count++;
            continue;
        }
        landmarks[i].hit_count++;
        if (landmarks[i].hit_count <= 5)
            fprintf(stderr, "[step %lu] landmark $%04X (%s) hit #%d\n",
                    step, pc, landmarks[i].name, landmarks[i].hit_count);
    }
}

/* The core's diagnostics, formatted exactly as the sink expects: each
 * message carries a `category` argument, restored here as a "[cat] "
 * prefix so output is byte-for-byte what make test verifies. */
static void cli_log(void *userdata, P2500LogLevel level, const char *category,
                    const char *message) {
    (void)userdata; (void)level;
    fprintf(stderr, "[%s] %s\n", category, message);
}

/* --watch reports, printed exactly as they always were - the text is built
 * in core/debug.c now so the GUI's log panel shows the same line. */
static void cli_watch(void *userdata, uint16_t addr, uint8_t was, uint8_t now,
                      const char *text) {
    (void)userdata; (void)addr; (void)was; (void)now;
    fprintf(stderr, "%s\n", text);
}

/* --state: every device's live state, through the same label/value lines the
 * GUI's device panel draws. Having it here is not duplication
 * for its own sake - it is how a panel's claims get checked without a
 * display, and how tests/run_tests.sh can assert on device state at all. */
/* --sysinfo: the same report the GUI's System panel draws, from the same
 * core call, so a panel cannot quietly start lying about what is running. */
static void print_sysinfo(const P2500Machine *m, const P2500Debug *d) {
    static P2500SysLine lines[P2500_SYSINFO_MAX_LINES];
    const int n = p2500_sysinfo(m, d, "symbols", lines, P2500_SYSINFO_MAX_LINES);
    printf("\nSystem information\n");
    for (int i = 0; i < n; i++) {
        switch (lines[i].kind) {
        case P2500_SYS_HEADING: printf("\n[%s]\n", lines[i].label); break;
        case P2500_SYS_NOTE:    printf("  %s\n", lines[i].value); break;
        case P2500_SYS_ROW:
        default:                printf("  %-26s %s\n", lines[i].label,
                                       lines[i].value); break;
        }
    }
}

static void print_state(const P2500Machine *m) {
    printf("\nDevice state\n");
    for (int t = 0; t < P2500_DBG_TOPICS; t++) {
        printf("\n[%s]\n", p2500_debug_topic_name((P2500DebugTopic)t));
        int n = p2500_debug_topic_lines(m, (P2500DebugTopic)t);
        for (int l = 0; l < n; l++) {
            char label[48], value[192];
            p2500_debug_line(m, (P2500DebugTopic)t, l,
                             label, sizeof label, value, sizeof value);
            printf("  %-22s %s\n", label, value);
        }
    }
}

/* Monotonic wall-clock seconds. Used for --speed's throttle and for the
 * host-speed line in the exit report - never for anything the guest can
 * observe, which is driven by T-states alone. */
static double wall_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void wall_sleep(double secs) {
    struct timespec ts;
    if (secs <= 0.0) return;
    ts.tv_sec = (time_t)secs;
    ts.tv_nsec = (long)((secs - (double)ts.tv_sec) * 1e9);
    nanosleep(&ts, NULL);
}

static uint8_t *read_whole_file(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_size = (size_t)sz;
    return buf;
}

/* Copy whatever the serial line has decoded since last time. */
static void drain_serial(const P2500Machine *m, FILE *out, unsigned long *seen) {
    uint8_t buf[512];
    size_t n;
    while ((n = p2500_serial_drain(&m->serial, seen, buf, sizeof buf)) > 0)
        fwrite(buf, 1, n, out);
}

/* An address argument, strictly: see p2500_parse_addr. The message names
 * the flag, because "$01BF" unquoted reaches us as "bash1BF" or "BF" and
 * the user has no other way to see what went wrong (T105). */
static bool addr_arg(const char *flag, const char *s, uint16_t *out) {
    if (p2500_parse_addr(s, out)) return true;
    fprintf(stderr, "%s: '%s' is not an address - want 1-4 hex digits, "
                    "optionally $ or 0x (quote a $ from the shell)\n", flag, s);
    return false;
}

/* Printed on request (--help, to stdout, exit 0) and on a bad argument (to
 * stderr, exit 1) - one text, so the two can never drift apart. */
static void usage(FILE *out, const char *argv0) {
    fprintf(out, "usage: %s [--rom path] [--disk path] [--disk-b path] [--disk-c path]\n"
                 "  [--disk-d path] [--disks A,B,C,D]\n"
                 "  [--charrom path] [--cartridge path] [--serial-out path|-]\n"
                 "  [--dump-vram path] [--dump-vram-attr path] [--dump-screen file.ppm]\n"
                 "  [--phosphor green|white]\n"
                 "  [--dump-ram path]\n"
                 "  [--save-disk path] [--save-disk-b path] [--save-disk-c path]\n"
                 "  [--save-disk-d path] [--write-protect LETTERS]\n"
                 "  [--max-steps N] [--verbose-io] [--speed X|unlimited]\n"
                 "  [--peek ADDR:LEN ...] [--poke ADDR:HEXBYTES ...]\n"
                 "  [--watch ADDR[:LEN] ...] [--watch-break ADDR[:LEN] ...]\n"
                 "  [--count ADDR ...] [--type STRING] [--type-after MS]\n"
                 "  [--type-at MS:STRING ...]\n"
                 "  [--break ADDR ...] [--step-over ADDR]\n"
                 "  [--swap-at MS:PATH ...] [--push-at MS:STRING ...]\n"
                 "  [--state] [--sysinfo] [--disasm ADDR[:COUNT] ...]\n"
                 "  [--symbol ADDR:NAME ...] [--symbols FILE|auto ...]\n"
                 "  [--history] [--step-back N] [--seek N]\n"
                 "  [--back-to-break] [--back-to ADDR] [--verify-rewind N]\n"
                 "  [--no-stuck-detect] [--help]\n"
                 "\nA mounted disk is writable in memory and never written back to\n"
                 "the file it came from: --save-disk PATH writes the drive's image out\n"
                 "at exit, and --write-protect ab mounts those drives read-only, which\n"
                 "the guest sees as the write-protect tab (SENSE DRIVE STATUS reports\n"
                 "WP, a write terminates with NW).\n"
                 "\n--serial-out attaches a device to the serial/printer port: the\n"
                 "transmit handshake (port $05 bit 6) reads ready, and every byte\n"
                 "decoded off the line (port $04 bit 7, any baud rate) is written to\n"
                 "the file, or to stdout for '-'. Decoded text is logged as [serial]\n"
                 "either way; with nothing attached CBIOS holds printer output.\n"
                 "\nAddresses are hex, 1-4 digits, optionally $01BF, 0x01BF or 01BFh\n"
                 "(quote a $ from the shell). Symbol files are one `ADDR NAME` per line;\n"
                 "symbols/ shipped files name the IPL, CP/M's CBIOS and P25K_G's.\n"
                 "`--symbols auto` picks the one whose fingerprint matches the\n"
                 "build that is actually running.\n", argv0);
}

int main(int argc, char **argv) {
    printf("p2500-emu %s\n", P2500_VERSION_STR);

    const char *rom_path = "roms/ipl.bin";
    const char *disk_paths[P2500_FDC_MAX_DRIVES] = {0};
    const char *cart_path = NULL;
    const char *serial_out_path = NULL;
    const char *vram_dump_path = NULL;
    const char *vram_attr_dump_path = NULL;
    const char *screen_dump_path = NULL;
    P2500PhosphorId phosphor = P2500_PHOSPHOR_GREEN;
    const char *charrom_path = "roms/charrom.bin";
    unsigned long max_steps = 2000000UL;
    /* --type-after MS: emulated milliseconds to wait before the first
     * queued keystroke. See keyboard.h for why this is needed. */
    unsigned long type_after_ms = 4000;
    bool verbose_io = false;
    /* --speed X - hold the run to X times the real machine's rate. 0 is
     * unlimited and is the DEFAULT, unlike the GUI: a batch run has nobody
     * watching it and every test wants it flat out. The throttle is here for
     * the cases where wall-clock time is the point - watching a demo's
     * console output arrive at the pace the hardware would manage, or pacing
     * a run against something outside the emulator. */
    double speed = 0.0;
    /* --type STRING - queues bytes to deliver one per port $06 (console
     * RX) read, simulating keystrokes. Supports \r \n \t \\ and \xHH.
     * CP/M wants CR (\r), not LF, to end a line. */
    #define MAX_TYPE_LEN 4096
    static uint8_t type_buf[MAX_TYPE_LEN];
    static unsigned long type_release[MAX_TYPE_LEN];
    size_t type_len = 0;
    /* --peek ADDR:LEN - hex-dump `len` bytes at `addr` (bank-aware, same
     * view the CPU has) at exit. For live debugging of whatever region a
     * stuck run's PC/DE/HL point at, when no static disassembly of that
     * region exists yet. */
    #define MAX_PEEKS 8
    struct { uint16_t addr; uint16_t len; } peeks[MAX_PEEKS];
    int num_peeks = 0;
    /* --poke ADDR:HEXBYTES - directly seed RAM before running, e.g. to
     * plant a synthetic request block for testing a device in isolation. */
    #define MAX_POKES 8
    struct { uint16_t addr; uint8_t bytes[64]; size_t len; } pokes[MAX_POKES];
    int num_pokes = 0;
    /* --watch ADDR[:LEN], --count ADDR and --break ADDR all live in
     * core/debug.c, so the GUI drives the identical code.
     * --watch reports every change to a byte, naming the instruction that
     * wrote it; --watch-break also stops the run there. --count answers
     * "does this handler ever actually run?"; --break stops the run at a PC
     * so the exit report describes that exact moment.
     * With no --watch given, $0003 and $0039 are watched by default - the
     * two page-zero corruption canaries. */
    P2500Debug dbg;
    p2500_debug_init(&dbg);
    dbg.on_watch = cli_watch;
    /* --state - dump every device's live state at exit. --disasm ADDR:N -
     * disassemble N instructions from ADDR, bank-aware, at exit. */
    bool dump_state = false;
    /* --sysinfo - the system-information report (core/sysinfo.h). Separate
     * from --state: that is device registers, this is what the machine IS. */
    bool dump_sysinfo = false;
    #define MAX_DISASM 4
    struct { uint16_t addr; unsigned count; } disasms[MAX_DISASM];
    int num_disasms = 0;
    const char *ram_dump_path = NULL;
    /* Where each drive's image should be written at exit, and which drives
     * are mounted with the write-protect tab in place. Writes land in the
     * in-memory buffer either way; nothing here ever writes back over the
     * file a disk was loaded from, because several of this project's images
     * are the only copies in existence. */
    const char *save_disk_paths[P2500_FDC_MAX_DRIVES] = {0};
    unsigned write_protect = 0;
    /* --step-over ADDR - run to ADDR, then run the CALL there to completion
     * and stop on the instruction after it. The headless half of the GUI's
     * Step over button, and the reason that button's SP guard has a test:
     * "where does this CALL come back to, and with what" is a question the
     * harness could not ask before. */
    long step_over_addr = -1;
    bool step_over_armed = false;
    /* The instruction at ADDR is not always a CALL. "Step over" anything
     * else means a plain single step - and a single step cannot be a
     * breakpoint on the next address, because a JP or RET does not go
     * there. So it is counted, not watched. */
    unsigned long step_over_stop_at = 0;
    bool step_over_counting = false;
    /* --history and the rewind flags (core/history.h): seek to an
     * instruction that has already been executed, by restoring a snapshot
     * and replaying. Recording is opt-in because it is not free - 7 MB of
     * ring and a 109 KB memcpy per emulated field - and asking for any
     * rewind turns it on. All of them act once the run has STOPPED, so the
     * exit report, --state and --disasm describe the rewound moment. */
    bool want_history = false;
    long back_steps = -1;     /* --step-back N */
    long seek_to = -1;        /* --seek N */
    bool back_to_break = false; /* --back-to-break */
    long back_to_pc = -1;     /* --back-to ADDR */
    long verify_rewind = -1;  /* --verify-rewind N */
    P2500History *hist = NULL;
    int exit_status = 0;
    bool stuck_detect = true;
    /* --symbols auto: identify the running build by fingerprint once it is
     * resident, rather than being told which disk is in the drive. */
    bool auto_symbols = false;
    /* --swap-at MS:PATH - change the disk in the drive partway through a
     * run, the way a person would. Reads pick the new disk up at once - a
     * DIR straight after a swap lists it - because CP/M re-reads the
     * directory every time. What the swap does cost is write access: BDOS
     * notices the directory checksum has changed and marks the drive
     * read-only until a warm boot. Times are emulated milliseconds, like
     * --type-after. */
    #define MAX_SWAPS 4
    struct { unsigned long at_ms; const char *path; uint8_t *buf; size_t size;
             unsigned unit; bool done; } swaps[MAX_SWAPS];
    int num_swaps = 0;
    /* --push-at drives the LIVE keyboard ring - the same call a GUI keypress
     * makes (p2500_keyboard_push) - rather than the scripted queue. It exists
     * so the front-end input path is covered by a headless test. */
    struct { unsigned long at_ms; const char *text; bool done; } pushes[MAX_SWAPS];
    int num_pushes = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout, argv[0]);
            return 0;
        }
        else if (!strcmp(argv[i], "--rom") && i + 1 < argc) rom_path = argv[++i];
        else if (!strcmp(argv[i], "--disk") && i + 1 < argc) disk_paths[0] = argv[++i];
        else if (!strcmp(argv[i], "--disk-b") && i + 1 < argc) disk_paths[1] = argv[++i];
        else if (!strcmp(argv[i], "--disk-c") && i + 1 < argc) disk_paths[2] = argv[++i];
        else if (!strcmp(argv[i], "--disk-d") && i + 1 < argc) disk_paths[3] = argv[++i];
        /* --disks A,B,C,D fills the drives in order. Four is the HARDWARE's
         * number - PIO port A bits 4-7 are one select line per drive (T14) -
         * and not a claim about any BIOS: P25K_B's CBIOS maps three drive
         * letters (its per-drive records at $E880 end with a $03
         * terminator) and P25K_G's maps two. So a disk in D: is attached to
         * a drive the running CP/M will refuse to select, which is what a
         * real machine does too, and is why the slot exists anyway: it is
         * the drive, not the BIOS, that this models. */
        else if (!strcmp(argv[i], "--disks") && i + 1 < argc) {
            /* Split by hand rather than with strtok: an empty field must
             * SKIP a drive (`--disks a.raw,,c.raw` leaves B: empty), and
             * strtok collapses those away. */
            char *p = argv[++i];
            unsigned u = 0;
            for (;;) {
                char *comma = strchr(p, ',');
                if (comma) *comma = '\0';
                if (u >= P2500_FDC_MAX_DRIVES) {
                    fprintf(stderr, "--disks: at most %d images\n",
                            P2500_FDC_MAX_DRIVES);
                    return 1;
                }
                if (*p) disk_paths[u] = p;
                u++;
                if (!comma) break;
                p = comma + 1;
            }
        }
        else if (!strcmp(argv[i], "--cartridge") && i + 1 < argc) cart_path = argv[++i];
        else if (!strcmp(argv[i], "--dump-vram") && i + 1 < argc) vram_dump_path = argv[++i];
        else if (!strcmp(argv[i], "--dump-vram-attr") && i + 1 < argc) vram_attr_dump_path = argv[++i];
        else if (!strcmp(argv[i], "--dump-screen") && i + 1 < argc) screen_dump_path = argv[++i];
        else if (!strcmp(argv[i], "--phosphor") && i + 1 < argc) {
            if (!p2500_phosphor_by_name(argv[++i], &phosphor)) {
                fprintf(stderr, "--phosphor: no such screen colour: %s\n", argv[i]);
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--charrom") && i + 1 < argc) charrom_path = argv[++i];
        else if (!strcmp(argv[i], "--max-steps") && i + 1 < argc) max_steps = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--verbose-io")) verbose_io = true;
        else if (!strcmp(argv[i], "--speed") && i + 1 < argc) {
            const char *s = argv[++i];
            speed = (!strcmp(s, "unlimited") || !strcmp(s, "max")) ? 0.0 : atof(s);
            if (speed < 0.0) speed = 0.0;
        }
        else if (!strcmp(argv[i], "--type-after") && i + 1 < argc)
            type_after_ms = strtoul(argv[++i], NULL, 0);
        else if ((!strcmp(argv[i], "--type") || !strcmp(argv[i], "--type-at")) && i + 1 < argc) {
            bool timed = !strcmp(argv[i], "--type-at");
            const char *s = argv[++i];
            unsigned long at_ms = 0;
            if (timed) {
                char *colon = strchr((char *)s, ':');
                if (!colon) { fprintf(stderr, "bad --type-at syntax, want MS:STRING\n"); return 1; }
                *colon = '\0';
                at_ms = strtoul(s, NULL, 0);
                s = colon + 1;
            }
            size_t seg_start = type_len;
            while (*s && type_len < MAX_TYPE_LEN) {
                if (*s == '\\' && s[1]) {
                    s++;
                    if (*s == 'r') { type_buf[type_len++] = '\r'; s++; }
                    else if (*s == 'n') { type_buf[type_len++] = '\n'; s++; }
                    else if (*s == 't') { type_buf[type_len++] = '\t'; s++; }
                    else if (*s == '\\') { type_buf[type_len++] = '\\'; s++; }
                    else if (*s == 'x' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
                        char hex[3] = {s[1], s[2], 0};
                        type_buf[type_len++] = (uint8_t)strtoul(hex, NULL, 16);
                        s += 3;
                    } else { type_buf[type_len++] = (uint8_t)*s; s++; }
                } else {
                    type_buf[type_len++] = (uint8_t)*s;
                    s++;
                }
            }
            /* --type uses the shared --type-after default, applied below;
               --type-at pins this segment to its own time. */
            for (size_t j = seg_start; j < type_len; j++)
                type_release[j] = timed ? at_ms : ULONG_MAX;
        }
        else if (!strcmp(argv[i], "--peek") && i + 1 < argc) {
            if (num_peeks >= MAX_PEEKS) { fprintf(stderr, "too many --peek args\n"); return 1; }
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (!colon) { fprintf(stderr, "bad --peek syntax, want ADDR:LEN (hex addr)\n"); return 1; }
            *colon = '\0';
            if (!addr_arg("--peek", arg, &peeks[num_peeks].addr)) return 1;
            peeks[num_peeks].len = (uint16_t)strtoul(colon + 1, NULL, 0);
            num_peeks++;
        }
        else if (!strcmp(argv[i], "--dump-ram") && i + 1 < argc) ram_dump_path = argv[++i];
        else if (!strcmp(argv[i], "--save-disk") && i + 1 < argc) save_disk_paths[0] = argv[++i];
        else if (!strcmp(argv[i], "--save-disk-b") && i + 1 < argc) save_disk_paths[1] = argv[++i];
        else if (!strcmp(argv[i], "--save-disk-c") && i + 1 < argc) save_disk_paths[2] = argv[++i];
        else if (!strcmp(argv[i], "--save-disk-d") && i + 1 < argc) save_disk_paths[3] = argv[++i];
        else if (!strcmp(argv[i], "--write-protect") && i + 1 < argc) {
            /* Drive letters, in any order and any case: `--write-protect a`,
             * `--write-protect ab`. An unknown letter is an error rather
             * than a drive that quietly stays writable. */
            for (const char *p = argv[++i]; *p; p++) {
                int d = (*p >= 'a' && *p <= 'z') ? *p - 'a' : (*p >= 'A' && *p <= 'Z') ? *p - 'A' : -1;
                if (d < 0 || d >= P2500_FDC_MAX_DRIVES) {
                    fprintf(stderr, "--write-protect: '%c' is not a drive letter (a-%c)\n",
                            *p, 'a' + P2500_FDC_MAX_DRIVES - 1);
                    return 1;
                }
                write_protect |= 1u << d;
            }
        }
        else if (!strcmp(argv[i], "--sysinfo")) dump_sysinfo = true;
        else if (!strcmp(argv[i], "--serial-out") && i + 1 < argc) serial_out_path = argv[++i];
        else if (!strcmp(argv[i], "--swap-at") && i + 1 < argc) {
            if (num_swaps >= MAX_SWAPS) { fprintf(stderr, "too many --swap-at args\n"); return 1; }
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (!colon) { fprintf(stderr, "bad --swap-at syntax, want MS:PATH\n"); return 1; }
            *colon = '\0';
            swaps[num_swaps].at_ms = strtoul(arg, NULL, 0);
            swaps[num_swaps].path = colon + 1;
            swaps[num_swaps].unit = 0;
            /* MS:B:PATH swaps into drive B rather than A. */
            if (swaps[num_swaps].path[0] && swaps[num_swaps].path[1] == ':' &&
                swaps[num_swaps].path[0] >= 'A' && swaps[num_swaps].path[0] < 'A' + P2500_FDC_MAX_DRIVES) {
                swaps[num_swaps].unit = (unsigned)(swaps[num_swaps].path[0] - 'A');
                swaps[num_swaps].path += 2;
            }
            swaps[num_swaps].buf = NULL;
            swaps[num_swaps].size = 0;
            swaps[num_swaps].done = false;
            num_swaps++;
        }
        else if (!strcmp(argv[i], "--push-at") && i + 1 < argc) {
            if (num_pushes >= MAX_SWAPS) { fprintf(stderr, "too many --push-at args\n"); return 1; }
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (!colon) { fprintf(stderr, "bad --push-at syntax, want MS:STRING\n"); return 1; }
            *colon = '\0';
            pushes[num_pushes].at_ms = strtoul(arg, NULL, 0);
            pushes[num_pushes].text = colon + 1;
            pushes[num_pushes].done = false;
            num_pushes++;
        }
        else if (!strcmp(argv[i], "--no-stuck-detect")) stuck_detect = false;
        else if ((!strcmp(argv[i], "--watch") || !strcmp(argv[i], "--watch-break"))
                 && i + 1 < argc) {
            const bool stop = argv[i][7] == '-';   /* --watch-break */
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (colon) *colon = '\0';
            uint16_t addr;
            if (!addr_arg(stop ? "--watch-break" : "--watch", arg, &addr)) return 1;
            uint16_t len = colon ? (uint16_t)strtoul(colon + 1, NULL, 0) : 1;
            int w = p2500_debug_add_watch(&dbg, addr, len);
            if (w < 0) { fprintf(stderr, "too many --watch args\n"); return 1; }
            if (stop) dbg.watch[w].stop = true;
        }
        else if (!strcmp(argv[i], "--count") && i + 1 < argc) {
            uint16_t addr;
            if (!addr_arg("--count", argv[++i], &addr)) return 1;
            if (p2500_debug_add_count(&dbg, addr) < 0) {
                fprintf(stderr, "too many --count args\n"); return 1;
            }
        }
        else if (!strcmp(argv[i], "--break") && i + 1 < argc) {
            uint16_t addr;
            if (!addr_arg("--break", argv[++i], &addr)) return 1;
            if (p2500_debug_add_break(&dbg, addr) < 0) {
                fprintf(stderr, "too many --break args\n"); return 1;
            }
        }
        else if (!strcmp(argv[i], "--history")) want_history = true;
        else if (!strcmp(argv[i], "--step-back") && i + 1 < argc)
            back_steps = (long)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seek") && i + 1 < argc)
            seek_to = (long)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--back-to-break")) back_to_break = true;
        else if (!strcmp(argv[i], "--back-to") && i + 1 < argc) {
            uint16_t addr;
            if (!addr_arg("--back-to", argv[++i], &addr)) return 1;
            back_to_pc = addr;
        }
        else if (!strcmp(argv[i], "--verify-rewind") && i + 1 < argc)
            verify_rewind = (long)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--symbols") && i + 1 < argc &&
                 !strcmp(argv[i + 1], "auto")) {
            /* Deferred: nothing a symbol file fingerprints is in memory
             * yet, so the attempt belongs after the run. */
            auto_symbols = true;
            i++;
        }
        else if (!strcmp(argv[i], "--symbols") && i + 1 < argc) {
            char err[256] = {0};
            int trunc = 0;
            int n = p2500_debug_load_symbols(&dbg, argv[++i], &trunc, err, sizeof err);
            if (n < 0) { fprintf(stderr, "%s\n", err); return 1; }
            printf("Loaded %d symbol(s) from %s", n, argv[i]);
            if (trunc) printf(" (%d name(s) truncated to %d chars)",
                              trunc, P2500_DEBUG_SYMBOL_LEN - 1);
            printf("\n");
        }
        else if (!strcmp(argv[i], "--symbol") && i + 1 < argc) {
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (!colon || !colon[1]) {
                fprintf(stderr, "bad --symbol syntax, want ADDR:NAME\n"); return 1;
            }
            *colon = '\0';
            uint16_t addr;
            if (!addr_arg("--symbol", arg, &addr)) return 1;
            if (p2500_debug_add_symbol(&dbg, addr, colon + 1) < 0) {
                fprintf(stderr, "too many --symbol args\n"); return 1;
            }
        }
        else if (!strcmp(argv[i], "--step-over") && i + 1 < argc) {
            uint16_t addr;
            if (!addr_arg("--step-over", argv[++i], &addr)) return 1;
            step_over_addr = addr;
            if (p2500_debug_add_break(&dbg, (uint16_t)step_over_addr) < 0) {
                fprintf(stderr, "too many breakpoints for --step-over\n"); return 1;
            }
        }
        else if (!strcmp(argv[i], "--state")) dump_state = true;
        else if (!strcmp(argv[i], "--disasm") && i + 1 < argc) {
            if (num_disasms >= MAX_DISASM) { fprintf(stderr, "too many --disasm args\n"); return 1; }
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (colon) *colon = '\0';
            if (!addr_arg("--disasm", arg, &disasms[num_disasms].addr)) return 1;
            disasms[num_disasms].count = colon ? (unsigned)strtoul(colon + 1, NULL, 0) : 16;
            if (disasms[num_disasms].count == 0) disasms[num_disasms].count = 1;
            num_disasms++;
        }
        else if (!strcmp(argv[i], "--poke") && i + 1 < argc) {
            if (num_pokes >= MAX_POKES) { fprintf(stderr, "too many --poke args\n"); return 1; }
            char *arg = argv[++i];
            char *colon = strchr(arg, ':');
            if (!colon) { fprintf(stderr, "bad --poke syntax, want ADDR:HEXBYTES\n"); return 1; }
            *colon = '\0';
            if (!addr_arg("--poke", arg, &pokes[num_pokes].addr)) return 1;
            const char *hex = colon + 1;
            size_t n = strlen(hex) / 2;
            bool hex_ok = n > 0 && strlen(hex) % 2 == 0 && n <= sizeof(pokes[0].bytes);
            for (const char *h = hex; hex_ok && *h; h++) hex_ok = isxdigit((unsigned char)*h);
            if (!hex_ok) {
                fprintf(stderr, "--poke: '%s' is not an even run of hex digits (at most %zu bytes)\n",
                        hex, sizeof(pokes[0].bytes));
                return 1;
            }
            for (size_t j = 0; j < n; j++) {
                char byte_str[3] = {hex[j * 2], hex[j * 2 + 1], 0};
                pokes[num_pokes].bytes[j] = (uint8_t)strtoul(byte_str, NULL, 16);
            }
            pokes[num_pokes].len = n;
            num_pokes++;
        } else {
            fprintf(stderr, "unknown or malformed argument: %s\n", argv[i]);
            usage(stderr, argv[0]);
            return 1;
        }
    }

    P2500Machine m;
    p2500_init(&m);
    p2500_set_log(&m, cli_log, NULL);
    m.verbose_unknown_ports = verbose_io;

    if (!p2500_load_rom(&m, rom_path)) {
        fprintf(stderr, "failed to load ROM from %s\n", rom_path);
        return 1;
    }
    printf("Loaded ROM from %s\n", rom_path);
    resolve_rom_landmarks(&m);

    /* Only --dump-screen needs the character generator, so a missing one is
     * a warning rather than fatal - every other mode works without it. */
    if (!p2500_load_charrom(&m, charrom_path) && screen_dump_path)
        fprintf(stderr, "warning: no character ROM at %s; --dump-screen will be blank\n",
                charrom_path);

    uint8_t *disk_buf[P2500_FDC_MAX_DRIVES] = {0};
    for (unsigned u = 0; u < P2500_FDC_MAX_DRIVES; u++) {
        if (!disk_paths[u]) continue;
        size_t n = 0;
        disk_buf[u] = read_whole_file(disk_paths[u], &n);
        if (!disk_buf[u]) {
            fprintf(stderr, "failed to load disk image %s\n", disk_paths[u]);
            return 1;
        }
        if (write_protect & (1u << u))
            p2500_fdc_attach(&m.fdc, u, disk_buf[u], n);
        else
            p2500_fdc_attach_writable(&m.fdc, u, disk_buf[u], n);
        printf("Loaded %c: from %s (%zu bytes%s)\n", 'A' + (int)u, disk_paths[u], n,
               (write_protect & (1u << u)) ? ", write-protected" : "");
        char label[96], from[256];
        if (p2500_debug_identify_disk(disk_buf[u], n, "symbols",
                                      label, sizeof label, from, sizeof from) == 1)
            printf("  %c: is %s (recognised by %s)\n", 'A' + (int)u, label, from);
    }
    if (type_len > 0) {
        p2500_keyboard_init(&m.keyboard, type_buf, type_len);
        for (size_t j = 0; j < type_len; j++)
            type_release[j] = (type_release[j] == ULONG_MAX ? type_after_ms : type_release[j])
                              * (P2500_CPU_HZ / 1000u);
        m.keyboard.release_at = type_release;
        printf("Queued %zu bytes to type on port $06 (untimed segments start at %lu ms)\n",
               type_len, type_after_ms);
    }
    m.fdc.verbose = verbose_io; /* also wanted with no disk attached */
    m.pio.verbose = verbose_io;
    /* The daisy chain was the one device the harness could not see, while
     * the GUI's log panel could. */
    m.intctl.verbose = verbose_io;
    m.dma.verbose = verbose_io;
    m.ctc.verbose = verbose_io;
    m.cartridge.verbose = verbose_io;
    m.keyboard.verbose = verbose_io;
    m.serial.verbose = verbose_io;
    m.serial.log_decoded = true; /* decoded serial/printer text: the only view of output that does not go to the screen */

    /* --serial-out: something is plugged into the serial/printer port. */
    FILE *serial_out = NULL;
    unsigned long serial_seen = 0;
    if (serial_out_path) {
        serial_out = strcmp(serial_out_path, "-") ? fopen(serial_out_path, "wb") : stdout;
        if (!serial_out) { fprintf(stderr, "cannot open --serial-out %s\n", serial_out_path); return 1; }
        m.serial_device_ready = true;
        printf("Serial/printer port: device attached, output to %s\n",
               serial_out == stdout ? "stdout" : serial_out_path);
    }

    for (int sw = 0; sw < num_swaps; sw++) {
        swaps[sw].buf = read_whole_file(swaps[sw].path, &swaps[sw].size);
        if (!swaps[sw].buf) {
            fprintf(stderr, "failed to load swap disk image %s\n", swaps[sw].path);
            return 1;
        }
        printf("Will swap in %s (%zu bytes) at %lu ms emulated\n",
               swaps[sw].path, swaps[sw].size, swaps[sw].at_ms);
    }

    uint8_t *cart_buf = NULL;
    size_t cart_size = 0;
    if (cart_path) {
        cart_buf = read_whole_file(cart_path, &cart_size);
        if (!cart_buf) { fprintf(stderr, "failed to load cartridge stream %s\n", cart_path); return 1; }
        m.cartridge.stream = cart_buf;
        m.cartridge.stream_len = cart_size;
        printf("Loaded cartridge stream from %s (%zu bytes)\n", cart_path, cart_size);
    }

    for (int p = 0; p < num_pokes; p++) {
        for (size_t j = 0; j < pokes[p].len; j++)
            m.ram[(uint16_t)(pokes[p].addr + j)] = pokes[p].bytes[j];
        printf("Poked %zu bytes at $%04X: ", pokes[p].len, pokes[p].addr);
        for (size_t j = 0; j < pokes[p].len; j++)
            printf("%02X ", m.ram[(uint16_t)(pokes[p].addr + j)]);
        printf("\n");
    }

    const unsigned STUCK_WINDOW = 200000;
    const unsigned CHECK_INTERVAL = 5000;
    const unsigned STUCK_DISTINCT_THRESHOLD = 8;
    /* Counting *distinct* addresses alone misses cycles - a deadlock loop
     * that walks many addresses can run the full step budget reporting
     * nothing. So also look for a repeating *state* sequence.
     *
     * It has to be state, not PC: the IPL's own 64K RAM test ($016B) is an
     * 11-instruction loop whose PC sequence repeats perfectly for hundreds
     * of thousands of steps while making real progress - only its
     * registers say so. A loop that repeats PC *and* every visible
     * register, unbroken for CYCLE_CONFIRM steps, cannot be making
     * progress: nothing it could still be waiting on is being sampled into
     * a register. (A polling wait on a memory location an ISR writes -
     * e.g. $EB02 - does repeat state, and is correctly
     * reported: the ISR that would break it is not running.) */
    const unsigned MAX_CYCLE_PERIOD = 2048;
    const unsigned CYCLE_CONFIRM = 20000;
    uint16_t *ring = malloc(sizeof(uint16_t) * STUCK_WINDOW);
    uint64_t *state_ring = malloc(sizeof(uint64_t) * STUCK_WINDOW);
    if (!ring || !state_ring) { fprintf(stderr, "out of memory allocating the PC ring\n"); return 1; }
    unsigned ring_pos = 0;
    bool ring_full = false;
    static bool seen[65536];
    unsigned detected_cycle = 0;

    unsigned long step = 0;
    int reset_visits = 0;
    const char *stop_reason = NULL;
    const double wall_start = wall_seconds();
    /* P2500_TRACE_FROM/TO, read once outside the step loop - the
     * environment cannot change under us. */
    const char *trace_from_env = getenv("P2500_TRACE_FROM");
    const char *trace_to_env = getenv("P2500_TRACE_TO");
    const bool tracing = trace_from_env && trace_to_env;
    const unsigned long trace_from = tracing ? strtoul(trace_from_env, NULL, 0) : 0;
    const unsigned long trace_to = tracing ? strtoul(trace_to_env, NULL, 0) : 0;

    if (dbg.watches == 0) { /* the two default page-zero canaries */
        p2500_debug_add_watch(&dbg, 0x0003, 1);
        p2500_debug_add_watch(&dbg, 0x0039, 1);
    }
    p2500_debug_baseline(&dbg, &m);

    if (back_steps >= 0 || seek_to >= 0 || back_to_break ||
        back_to_pc >= 0 || verify_rewind >= 0)
        want_history = true;
    if (want_history) {
        hist = p2500_history_create();
        if (!hist) { fprintf(stderr, "out of memory allocating the history ring\n"); return 1; }
    }

    for (; step < max_steps; step++) {
        uint16_t pc = m.cpu.pc;
        /* Captures only when one is due; the cadence lives in history.c so
         * this and the GUI rewind identically. A no-op when --history was
         * not asked for. */
        p2500_history_mark(hist, &m);

        /* --speed: sleep off whatever time the run is ahead by. Checked
         * every 8192 steps - about 5 ms of emulated time - because the check
         * costs a syscall and the sleep granularity is coarser than that
         * anyway. */
        if (speed > 0.0 && (step & 0x1FFF) == 0) {
            const double due = (double)m.cpu.cyc / ((double)P2500_CPU_HZ * speed);
            wall_sleep(due - (wall_seconds() - wall_start));
        }

        if (step_over_counting && step >= step_over_stop_at) {
            stop_reason = "--step-over: one instruction executed";
            break;
        }

        if (p2500_debug_before_step(&dbg, &m, step)) {
            /* --step-over's breakpoint is not a stop: it is the moment to
             * arm the one-shot and keep going. */
            if (step_over_addr >= 0 && !step_over_armed && dbg.hit_break >= 0 &&
                m.cpu.pc == (uint16_t)step_over_addr) {
                char over[96];
                /* Names first, so the line says what it is stepping over
                 * rather than quoting an address back. */
                p2500_debug_scan_symbols(&dbg, &m);
                p2500_disasm_sym(&m, &dbg, m.cpu.pc, over, sizeof over);
                step_over_armed = true;
                printf("--step-over $%04X: %s\n", m.cpu.pc, over);
                if (!p2500_debug_step_over(&dbg, &m)) {
                    printf("--step-over: not a CALL, single-stepping instead\n");
                    step_over_counting = true;
                    step_over_stop_at = step + 1;
                }
                p2500_debug_resume(&dbg);
            } else {
                /* A watchpoint stops one instruction past the write; the
                 * report above names the instruction that did it. */
                stop_reason = dbg.hit_watch >= 0 ? "--watch-break: a watched byte changed"
                            : dbg.hit_one_shot  ? "--step-over returned"
                                                : "--break reached";
                break;
            }
        }

        for (int pi = 0; pi < num_pushes; pi++) {
            if (pushes[pi].done) continue;
            if (m.cpu.cyc < pushes[pi].at_ms * (P2500_CPU_HZ / 1000u)) continue;
            for (const char *c = pushes[pi].text; *c; c++) {
                uint8_t b = (uint8_t)*c;
                if (b == '\\' && c[1]) { /* same escapes as --type */
                    c++;
                    b = (*c == 'r') ? 0x0D : (*c == 'n') ? 0x0A :
                        (*c == 't') ? 0x09 : (uint8_t)*c;
                }
                p2500_keyboard_push(&m.keyboard, b);
            }
            pushes[pi].done = true;
            fprintf(stderr, "[step %lu] pushed \"%s\" into the live keyboard ring\n",
                    step, pushes[pi].text);
        }

        for (int sw = 0; sw < num_swaps; sw++) {
            if (swaps[sw].done) continue;
            if (m.cpu.cyc < swaps[sw].at_ms * (P2500_CPU_HZ / 1000u)) continue;
            /* A swapped-in disk gets the same treatment as one mounted at
             * startup, write-protect tab included - otherwise a swap would
             * silently change whether the guest can write. */
            if (write_protect & (1u << swaps[sw].unit))
                p2500_fdc_attach(&m.fdc, swaps[sw].unit, swaps[sw].buf, swaps[sw].size);
            else
                p2500_fdc_attach_writable(&m.fdc, swaps[sw].unit, swaps[sw].buf, swaps[sw].size);
            swaps[sw].done = true;
            fprintf(stderr, "[step %lu] disk swapped: now %s (%zu bytes). Reads see it "
                            "immediately; CP/M marks the drive read-only until a warm "
                            "boot (Ctrl-C).\n",
                    step, swaps[sw].path, swaps[sw].size);
        }

        check_landmarks(&m, pc, step);

        if (tracing && step >= trace_from && step <= trace_to)
            fprintf(stderr, "[trace %lu] PC=$%04X op=%02X %02X %02X SP=$%04X BC=$%02X%02X DE=$%02X%02X HL=$%02X%02X A=$%02X\n",
                    step, pc, p2500_peek(&m, pc), p2500_peek(&m, (uint16_t)(pc+1)),
                    p2500_peek(&m, (uint16_t)(pc+2)),
                    m.cpu.sp, m.cpu.b, m.cpu.c, m.cpu.d, m.cpu.e, m.cpu.h, m.cpu.l, m.cpu.a);

        if (pc == 0x0000) {
            /* Re-entering $0000 means a runaway reset only while the IPL
             * still owns page zero, where $0000 is "JP $0100". Once CP/M is
             * up it is "JP $E203", the CBIOS warm-boot vector, and passing
             * through it is exactly what Ctrl-C at the prompt does - so
             * gate on the documented invariant rather than on the address. */
            bool ipl_owns_page_zero = p2500_peek(&m, 0) == 0xC3 &&
                                      p2500_peek(&m, 1) == 0x00 &&
                                      p2500_peek(&m, 2) == 0x01;
            reset_visits++;
            if (reset_visits > 1 && ipl_owns_page_zero) {
                stop_reason = "re-entered reset vector $0000 while the IPL still owns page zero";
                break;
            }
        }

        ring[ring_pos] = pc;
        state_ring[ring_pos] =
            (((uint64_t)pc) |
             ((uint64_t)m.cpu.sp << 16) |
             ((uint64_t)m.cpu.a << 32) |
             ((uint64_t)((m.cpu.b << 8) | m.cpu.c) << 40)) ^
            (((uint64_t)((m.cpu.d << 8) | m.cpu.e) * 0x9E3779B97F4A7C15ULL) >> 24) ^
            (((uint64_t)((m.cpu.h << 8) | m.cpu.l) * 0xC2B2AE3D27D4EB4FULL) >> 8);
        ring_pos = (ring_pos + 1) % STUCK_WINDOW;
        if (ring_pos == 0) ring_full = true;

        if (stuck_detect && ring_full && step % CHECK_INTERVAL == 0) {
            memset(seen, 0, sizeof(seen));
            unsigned distinct = 0;
            for (unsigned i = 0; i < STUCK_WINDOW; i++) {
                if (!seen[ring[i]]) { seen[ring[i]] = true; distinct++; }
            }
            if (distinct <= STUCK_DISTINCT_THRESHOLD) {
                stop_reason = "stuck: last window only touched a handful of distinct addresses";
                break;
            }
            /* Is the newest CYCLE_CONFIRM-step suffix periodic with some
             * period p <= MAX_CYCLE_PERIOD? ring_pos is the next slot to
             * write, so the newest entry sits at ring_pos-1, walking
             * backwards modulo the ring. */
            for (unsigned per = 1; per <= MAX_CYCLE_PERIOD; per++) {
                bool match = true;
                for (unsigned i = 0; i + per < CYCLE_CONFIRM; i++) {
                    unsigned a = (ring_pos + STUCK_WINDOW - 1 - i) % STUCK_WINDOW;
                    unsigned b = (ring_pos + STUCK_WINDOW - 1 - i - per) % STUCK_WINDOW;
                    if (state_ring[a] != state_ring[b]) { match = false; break; }
                }
                if (match) { detected_cycle = per; break; }
            }
            if (detected_cycle) {
                stop_reason = "stuck: the PC is repeating a fixed instruction cycle";
                break;
            }
        }

        if (m.cpu.halted) {
            stop_reason = "HALT";
            break;
        }

        /* p2500_step() runs one instruction, advances every peripheral by
         * that instruction's T-states, and then offers the interrupt daisy
         * chain's winner to the CPU core - see machine.c and intctl.h. */
        p2500_step(&m);
        if (serial_out && (step & 4095u) == 0) drain_serial(&m, serial_out, &serial_seen);
    }
    if (step >= max_steps && !stop_reason) stop_reason = "hit max-steps";
    if (serial_out) drain_serial(&m, serial_out, &serial_seen);

    printf("\nStopped after %lu steps: %s\n", step, stop_reason);

    /* ------------------------------------------------------------- rewind *
     *
     * Everything below runs on the stopped machine, so the whole report
     * that follows - Final:, --state, --disasm, the dumps - describes
     * wherever the rewind left it. A failed rewind says so and changes
     * nothing. */
    if (hist) {
        unsigned long oldest = 0, newest = 0;
        if (p2500_history_span(hist, &m, &oldest, &newest))
            printf("rewind: %d snapshot(s), instructions %lu..%lu seekable\n",
                   p2500_history_depth(hist), oldest, newest);
        else
            printf("rewind: no snapshots recorded\n");

        /* The determinism claim this whole feature rests on, asserted
         * rather than assumed: go back N instructions, come forward again,
         * and the machine must be the same machine down to the byte. */
        if (verify_rewind >= 0) {
            const unsigned long here = m.total_instructions;
            const unsigned long long before = p2500_history_digest(&m);
            if (!p2500_history_step_back(hist, &m, (unsigned long)verify_rewind)) {
                printf("rewind: cannot step back %ld - oldest snapshot is "
                       "instruction %lu\n", verify_rewind, oldest);
                exit_status = 1;
            } else {
                p2500_history_seek(hist, &m, here);
                const unsigned long long after = p2500_history_digest(&m);
                if (after == before && m.total_instructions == here) {
                    printf("rewind: verified - %ld instruction(s) back and forward "
                           "again is bit-identical (digest %016llx)\n",
                           verify_rewind, before);
                } else {
                    printf("rewind: MISMATCH after %ld instruction(s) - instruction "
                           "%lu digest %016llx, was %lu / %016llx\n",
                           verify_rewind, m.total_instructions, after, here, before);
                    exit_status = 1;
                }
            }
        }

        if (back_to_break) {
            const unsigned long here = m.total_instructions;
            if (p2500_history_prev_break(hist, &m, &dbg))
                printf("rewind: back to breakpoint $%04X at instruction %lu "
                       "(from %lu)\n", m.cpu.pc, m.total_instructions, here);
            else
                printf("rewind: no earlier breakpoint inside the recorded history\n");
        }

        if (back_to_pc >= 0) {
            const unsigned long here = m.total_instructions;
            if (p2500_history_prev_pc(hist, &m, (uint16_t)back_to_pc))
                printf("rewind: back to $%04X at instruction %lu (from %lu)\n",
                       m.cpu.pc, m.total_instructions, here);
            else
                printf("rewind: $%04lX is not in the recorded history\n",
                       (unsigned long)back_to_pc);
        }

        if (back_steps >= 0) {
            const unsigned long here = m.total_instructions;
            const uint16_t was_pc = m.cpu.pc;
            if (p2500_history_step_back(hist, &m, (unsigned long)back_steps))
                printf("rewind: stepped back %ld to instruction %lu, PC=$%04X "
                       "(from %lu, PC=$%04X)\n", back_steps, m.total_instructions,
                       m.cpu.pc, here, was_pc);
            else
                printf("rewind: no snapshot %ld instruction(s) back - oldest is "
                       "instruction %lu\n", back_steps, oldest);
        }

        if (seek_to >= 0) {
            const unsigned long here = m.total_instructions;
            if (p2500_history_seek(hist, &m, (unsigned long)seek_to))
                printf("rewind: sought to instruction %lu, PC=$%04X (from %lu)\n",
                       m.total_instructions, m.cpu.pc, here);
            else
                printf("rewind: instruction %ld is older than the oldest snapshot "
                       "(%lu)\n", seek_to, oldest);
        }
    }
    for (size_t i = 0; i < NUM_LANDMARKS; i++) {
        if (landmarks[i].gated_count > 0)
            printf("  (landmark $%04X (%s): %d hit(s) at this PC didn't match the "
                   "expected byte(s), not counted)\n",
                   landmarks[i].addr, landmarks[i].name, landmarks[i].gated_count);
    }
    if (detected_cycle)
        printf("  (repeating PC cycle of %u instructions detected)\n", detected_cycle);
    for (int c = 0; c < dbg.counts; c++) {
        if (dbg.count[c].hits)
            printf("  --count $%04X: %lu execution(s), first at step %lu\n",
                   dbg.count[c].addr, dbg.count[c].hits, dbg.count[c].first_step);
        else
            printf("  --count $%04X: never executed\n", dbg.count[c].addr);
    }
    printf("Emulated time: %.3f s (%lu T-states at %u Hz)\n",
           (double)m.cpu.cyc / (double)P2500_CPU_HZ, m.cpu.cyc, P2500_CPU_HZ);
    {
        /* What this host manages, which is the number to put beside BENCH's
         * timings when comparing the emulator against real hardware. */
        const double wall = wall_seconds() - wall_start;
        const double emulated = (double)m.cpu.cyc / (double)P2500_CPU_HZ;
        if (wall > 0.0)
            printf("Host speed: %.1fx real time (%.2f s of wall clock, "
                   "%.1f M instructions/s)%s\n",
                   emulated / wall, wall,
                   (double)m.total_instructions / wall / 1e6,
                   speed > 0.0 ? " - throttled by --speed" : "");
    }
    if (m.cartridge.reads || m.cartridge.writes)
        printf("Cartridge port $0F: %lu read(s), %lu write(s)\n", m.cartridge.reads, m.cartridge.writes);
    if (m.serial.bytes || m.serial.framing_errors)
        printf("Serial line (port $04 bit 7): %lu byte(s) decoded, bit period %lu T-states "
               "(~%lu baud), %lu framing error(s)\n", m.serial.bytes, m.serial.period,
               m.serial.period ? P2500_CPU_HZ / m.serial.period : 0ul, m.serial.framing_errors);
    if (m.serial.beep_events || m.serial.beep_active)
        printf("Beeper line (port $04 bit 5): %lu event(s), %lu edge(s)\n",
               m.serial.beep_events + (m.serial.beep_active ? 1u : 0u), m.serial.beep_edges);
    {
        int any = 0;
        for (int pn = 0; pn < 256; pn++)
            if (m.unhandled_out[pn] || m.unhandled_in[pn]) any = 1;
        if (any) {
            printf("Ports with no model (silently ignored):\n ");
            for (int pn = 0; pn < 256; pn++) {
                if (m.unhandled_out[pn])
                    printf(" $%02X out x%lu", pn, m.unhandled_out[pn]);
                if (m.unhandled_in[pn])
                    printf(" $%02X in x%lu", pn, m.unhandled_in[pn]);
            }
            printf("\n");
        }
    }
    if (m.attr_writes)
        printf("Video: %lu write(s) carrying an attribute; latch (port $0A) now $%02X\n",
               m.attr_writes, m.port0a_latch);
    if (m.unknown_bank_writes)
        printf("Port $05: %lu write(s) selected an undecoded $8000-$BFFF window\n",
               m.unknown_bank_writes);
    {
        /* MC6845 state. Nothing in the emulator reads these yet, so
         * printing them is the only way to see what the firmware
         * actually programmed. Field widths per the datasheet: R12/R13 and
         * R14/R15 are 14-bit pairs, so the high byte carries only 6 bits. */
        const uint8_t *r = m.crtc_regs;
        unsigned start = (unsigned)((r[12] & 0x3F) << 8 | r[13]);
        unsigned cursor = (unsigned)((r[14] & 0x3F) << 8 | r[15]);
        printf("CRTC (MC6845):");
        for (int ri = 0; ri < 18; ri++) printf(" %02X", r[ri]);
        printf("\n  %u cols x %u rows, %u scanlines/row, start $%04X, "
               "cursor $%04X (lines %u-%u%s)\n",
               r[1], r[6], (unsigned)(r[9] + 1), start, cursor,
               (unsigned)(r[10] & 0x1F), (unsigned)(r[11] & 0x1F),
               (r[10] & 0x60) == 0x20 ? ", hidden" :
               (r[10] & 0x40) ? ", blinking" : "");
    }
    /* Names, read out of the machine as it stands now rather than from a
     * table: before CP/M is up this adds nothing and the listing is
     * unchanged, which is the honest answer at that point. --symbol names
     * were added at parse time and so survive this. */
    if (auto_symbols) {
        char chosen[512] = {0};
        int added = p2500_debug_auto_symbols(&dbg, &m, "symbols", chosen,
                                             sizeof chosen);
        if (added > 0)
            printf("\nSymbols: %d from %s, matched against this machine's "
                   "own bytes\n", added, chosen);
        else if (added == 0)
            printf("\nSymbols: no file in symbols/ fingerprints this build\n");
        else
            printf("\nSymbols: symbols/ could not be read\n");
    }
    {
        int found = p2500_debug_scan_symbols(&dbg, &m);
        if (found > 0 && num_disasms > 0)
            printf("\nSymbols: %d from CP/M's page zero and CBIOS jump table"
                   " (%d in all)\n", found, dbg.syms);
    }

    printf("Interrupts (daisy chain order, requests/acknowledged):\n ");
    for (int i = 0; i < P2500_INT_SOURCES; i++) {
        int src = p2500_intctl_chain_order[i];
        printf(" %s %lu/%lu%s", p2500_intctl_name(src), m.intctl.requests[src],
               m.intctl.acknowledged[src],
               m.intctl.under_service[src] ? " (in service)" : "");
    }
    printf("\n");
    const char *final_sym = p2500_debug_symbol(&dbg, m.cpu.pc);
    printf("Final: PC=$%04X%s%s%s SP=$%04X A=$%02X BC=$%02X%02X DE=$%02X%02X "
           "HL=$%02X%02X I=$%02X IM=%d IFF1=%d halted=%d\n",
           m.cpu.pc, final_sym ? " (" : "", final_sym ? final_sym : "",
           final_sym ? ")" : "",
           m.cpu.sp, m.cpu.a, m.cpu.b, m.cpu.c, m.cpu.d, m.cpu.e,
           m.cpu.h, m.cpu.l, m.cpu.i, m.cpu.interrupt_mode, m.cpu.iff1, m.cpu.halted);

    if (ring_full) {
        memset(seen, 0, sizeof(seen));
        unsigned distinct = 0;
        printf("\nDistinct addresses in the last %u steps: ", STUCK_WINDOW);
        for (unsigned i = 0; i < STUCK_WINDOW; i++) {
            if (!seen[ring[i]]) { seen[ring[i]] = true; distinct++; }
        }
        printf("%u\n", distinct);
        if (distinct <= 40) {
            memset(seen, 0, sizeof(seen));
            printf("Addresses: ");
            for (unsigned i = 0; i < STUCK_WINDOW; i++) {
                if (!seen[ring[i]]) { seen[ring[i]] = true; printf("$%04X ", ring[i]); }
            }
            printf("\n");
        }
    }

    if (verbose_io) {
        printf("\nRAM $FE00-$FEFF (IM2 template + device-descriptor scratch area):\n");
        for (int row = 0; row < 16; row++) {
            printf("  $FE%02X: ", row * 16);
            for (int col = 0; col < 16; col++)
                printf("%02X ", m.ram[0xFE00 + row * 16 + col]);
            printf("\n");
        }
    }
    printf("\nMemory $0000-$000F as the CPU would see it (sanity check - should be "
           "the ROM's own reset vector table whenever the EPROM is banked in): ");
    for (int i = 0; i < 16; i++) printf("%02X ", p2500_peek(&m, (uint16_t)i));
    printf("\n");

    for (int p = 0; p < num_peeks; p++) {
        printf("\n--peek $%04X:%u\n", peeks[p].addr, peeks[p].len);
        for (int row = 0; row * 16 < peeks[p].len; row++) {
            uint16_t base = (uint16_t)(peeks[p].addr + row * 16);
            printf("  $%04X: ", base);
            for (int col = 0; col < 16 && row * 16 + col < peeks[p].len; col++)
                printf("%02X ", p2500_peek(&m, (uint16_t)(base + col)));
            printf("\n");
        }
    }

    for (int di = 0; di < num_disasms; di++) {
        printf("\n--disasm $%04X:%u\n", disasms[di].addr, disasms[di].count);
        uint16_t at = disasms[di].addr;
        for (unsigned k = 0; k < disasms[di].count; k++) {
            char text[96];
            int len = p2500_disasm_sym(&m, &dbg, at, text, sizeof text);
            const char *label = p2500_debug_symbol(&dbg, at);
            if (label) printf("  %s:\n", label);
            printf("  $%04X: ", at);
            for (int b = 0; b < 4; b++)
                if (b < len) printf("%02X ", p2500_peek(&m, (uint16_t)(at + b)));
                else printf("   ");
            printf(" %s\n", text);
            at = (uint16_t)(at + len);
        }
    }

    if (dump_sysinfo) print_sysinfo(&m, &dbg);
    if (dump_state) print_state(&m);

    if (ram_dump_path) {
        FILE *f = fopen(ram_dump_path, "wb");
        if (f) {
            fwrite(m.ram, 1, P2500_RAM_SIZE, f);
            fclose(f);
            printf("Wrote the full 64K RAM image to %s\n", ram_dump_path);
        } else {
            fprintf(stderr, "failed to write RAM dump to %s\n", ram_dump_path);
        }
    }

    /* --save-disk: the in-memory image, whether or not the guest wrote to
     * it, to the path asked for and never over the source file. Reported
     * either way - a save of an untouched image is a legitimate thing to
     * ask for (it is how a test establishes a baseline), but silence about
     * it would leave "did my write land?" unanswerable. */
    for (unsigned u = 0; u < P2500_FDC_MAX_DRIVES; u++) {
        if (!save_disk_paths[u]) continue;
        if (!disk_buf[u]) {
            fprintf(stderr, "--save-disk: nothing is mounted in %c:\n", 'A' + (int)u);
            exit_status = 1;
            continue;
        }
        FILE *f = fopen(save_disk_paths[u], "wb");
        size_t wrote = f ? fwrite(disk_buf[u], 1, m.fdc.disk_size[u], f) : 0;
        if (f) fclose(f);
        if (wrote == m.fdc.disk_size[u]) {
            printf("Wrote %c: (%zu bytes, %lu sector(s) written by the guest) to %s\n",
                   'A' + (int)u, wrote, m.fdc.sectors_written[u], save_disk_paths[u]);
        } else {
            fprintf(stderr, "failed to write %c: image to %s\n", 'A' + (int)u, save_disk_paths[u]);
            exit_status = 1;
        }
    }

    if (vram_dump_path) {
        FILE *f = fopen(vram_dump_path, "wb");
        if (f) {
            fwrite(m.vram, 1, P2500_VRAM_SIZE, f);
            fclose(f);
            printf("Wrote video RAM ($8000-$BFFF) to %s\n", vram_dump_path);
        } else {
            fprintf(stderr, "failed to write vram dump to %s\n", vram_dump_path);
        }
    }

    if (vram_attr_dump_path) {
        FILE *f = fopen(vram_attr_dump_path, "wb");
        if (f) {
            fwrite(m.vram_attr, 1, P2500_VRAM_SIZE, f);
            fclose(f);
            printf("Wrote the video attribute plane to %s\n", vram_attr_dump_path);
        } else {
            fprintf(stderr, "failed to write attribute dump to %s\n", vram_attr_dump_path);
        }
    }

    if (screen_dump_path) {
        /* Renders through the core's own p2500_video_render,
         * the same call the GUI makes, so the two agree by construction
         * rather than by two parallel implementations staying in step. */
        P2500VideoInfo vi;
        p2500_video_info(&m, &vi);
        uint32_t *fb = calloc((size_t)vi.width * vi.height, sizeof(uint32_t));
        FILE *f = fb ? fopen(screen_dump_path, "wb") : NULL;
        if (f) {
            /* The palette comes out of the core's own table rather than
             * being repeated here, so this and the GUI cannot drift. */
            p2500_video_render(&m, p2500_phosphor(phosphor), true, fb, vi.width);
            fprintf(f, "P6\n%d %d\n255\n", vi.width, vi.height);
            for (int py = 0; py < vi.height; py++)
                for (int px = 0; px < vi.width; px++) {
                    uint32_t c = fb[(size_t)py * vi.width + px];
                    fputc((int)((c >> 16) & 0xFF), f);
                    fputc((int)((c >> 8) & 0xFF), f);
                    fputc((int)(c & 0xFF), f);
                }
            fclose(f);
            printf("Wrote a %dx%d render to %s\n", vi.width, vi.height, screen_dump_path);
        } else {
            fprintf(stderr, "failed to write screen dump to %s\n", screen_dump_path);
        }
        free(fb);
    }

    for (int sw = 0; sw < num_swaps; sw++) free(swaps[sw].buf);
    for (unsigned u = 0; u < P2500_FDC_MAX_DRIVES; u++) free(disk_buf[u]);
    free(ring);
    free(state_ring);

    free(cart_buf);
    p2500_history_destroy(hist);
    if (serial_out) {
        /* A frame still in flight when the run stopped: let the line go
         * idle so it decodes. Done last, because it moves the machine past
         * where every report above describes it. */
        p2500_serial_poll(&m.serial, m.cpu.cyc + 2u * m.serial.idle);
        drain_serial(&m, serial_out, &serial_seen);
        if (serial_out != stdout) fclose(serial_out);
        else fflush(stdout);
    }
    return exit_status;
}
