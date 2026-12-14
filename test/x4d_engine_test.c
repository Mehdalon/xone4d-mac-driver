// Engine test without the plug-in around it: start/stop cycles, the restart after the system took the requests back
// (what happens on sleep), and a client thread that keeps doing I/O through all of it, as the HAL might.
// Built by build.sh as x4d_engine_test; made for the sanitizer builds. Needs the mixer, plays silence.
//   x4d_engine_test [cycles]      default 3
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "x4d_engine.h"

static int fails, checks;
static _Atomic int quit, lost_calls, session;      // session: bumped whenever sample time may start again
static void check(int ok, const char* what) {
    checks++;
    if (!ok) fails++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
}
static void logline(const char* l) {
    if (getenv("X4D_LOG_STDERR")) fprintf(stderr, "%s\n", l);
}
static void on_lost(void) { atomic_fetch_add(&lost_calls, 1); }
static void on_midi(void) {}

// what the HAL's I/O thread does, also while the engine is stopped or restarting
static void* client(void* a) {
    (void)a;
    static float buf[256 * X4D_CH];
    double st = 0, prev = -1;
    uint64_t ht = 0, prev_ht = 0;
    int64_t pos = 0;
    int ses = -1;
    while (!atomic_load(&quit)) {
        int s0 = atomic_load(&session);
        x4d_zero_timestamp(&st, &ht);
        if (s0 != ses || s0 != atomic_load(&session)) ses = -1, prev = -1;
        else if (st < prev || (st > prev && ht <= prev_ht)) {
            printf("  FAIL  zero time stamp went backwards (%.0f after %.0f)\n", st, prev);
            fails++;
        }
        if (s0 == atomic_load(&session)) ses = s0, prev = st, prev_ht = ht;
        x4d_read(pos, buf, 256);
        memset(buf, 0, sizeof buf);
        x4d_write(pos + 512, buf, 256);
        pos += 256;
        X4dMidiEvent ev[64];
        x4d_midi_recv(ev, 64);
        usleep(2000);
    }
    return NULL;
}

static uint64_t frames_in(void) {
    X4dStats s;
    x4d_stats_peek(&s);
    return s.in_frames;
}

int main(int argc, char** argv) {
    int cycles = argc > 1 ? atoi(argv[1]) : 3;
    pthread_t th;
    x4d_midi_notify(on_midi);
    pthread_create(&th, NULL, client, NULL);
    printf("Before the first start\n");
    x4d_stop();
    x4d_health();
    x4d_debug_abort();
    check(!x4d_running(), "stop, health and abort without a start do nothing");
    for (int i = 0; i < cycles; i++) {
        printf("Cycle %d\n", i + 1);
        atomic_fetch_add(&session, 1);
        int rc = x4d_start(i & 1 ? 44100 : 48000, NULL, logline, on_lost);
        if (rc == X4D_NOT_FOUND || rc == X4D_BUSY) {
            printf("  no mixer (%d): %s\n", rc, rc == X4D_BUSY ? "another program has it" : "not on the bus");
            check(!x4d_running(), "not running");
            x4d_stop();
            x4d_io_begin();
            usleep(300000);
            x4d_io_end();
            continue;
        }
        check(rc == X4D_OK, "start");
        if (rc) continue;
        atomic_fetch_add(&session, 1);
        x4d_io_begin();
        atomic_fetch_add(&session, 1);
        usleep(700000);
        uint64_t a = frames_in();
        usleep(500000);
        uint64_t b = frames_in();
        check(b > a + 15000 && b < a + 40000, "capture frames arrive at about the nominal rate");
        x4d_health();
        usleep(100000);
        x4d_health();
        X4dStats s;
        x4d_stats_peek(&s);
        check(s.recoveries == 0, "the watchdog leaves a healthy stream alone");

        x4d_debug_abort();                           // as on sleep: every request comes back "aborted"
        int back = 0;
        for (int k = 0; k < 100 && !back; k++) {
            usleep(100000);
            if (k % 13 == 12) x4d_health();          // the plug-in's supervisor does this every 2 s
            x4d_stats_peek(&s);
            uint64_t f0 = s.in_frames;
            usleep(50000);
            back = s.recoveries >= 1 && frames_in() > f0;
        }
        x4d_stats_peek(&s);
        check(back, "stream restarted by itself after the requests were taken back");
        printf("        restarts needed: %u\n", (unsigned)s.recoveries);
        check(s.recoveries <= 3, "at most three tries");
        check(x4d_running() && !atomic_load(&lost_calls), "still running, not reported lost");
        check(s.in_bad == 0 && s.out_bad == 0, "no transfer errors");
        x4d_io_end();
        x4d_stop();
        check(!x4d_running(), "stop");
        x4d_stop();                                  // twice is allowed
        usleep(200000);
    }
    atomic_store(&quit, 1);
    pthread_join(th, NULL);
    printf("\n%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
