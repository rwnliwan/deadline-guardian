/*
 * Deadline Guardian - QNX Global Hackathon, Robotics & Medical.
 *
 * One binary, several process modes:
 *   deadline_guardian supervisor [--control] [--seconds N]
 *   deadline_guardian vitalsd|sensor|watchdog|alarm|hog   (spawned by supervisor)
 *
 * Sensor streams simulated HR/SpO2 at 10 Hz by write() to the
 * /dev/vitals QNX resource manager; the alarm reads samples from it.
 * Counters/dashboard state live in POSIX shared memory.
 * Nuisance artifacts (brief SpO2 dips) are suppressed by a persistence
 * filter in the alarm process; only sustained, cross-signal-consistent
 * episodes are forwarded as alarms. Every forwarded alarm is timed
 * against a 50 ms response deadline and misses are counted.
 * The supervisor restarts the sensor and watchdog if they die.
 * Control mode demotes the alarm below the CPU-load processes so the
 * same load visibly misses the deadline (same app vs itself).
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/mman.h>
#include <sys/resmgr.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define SHM_NAME "/deadline_guardian_state"
#define SAMPLE_HZ 10
#define DEADLINE_MS 50.0
#define PERSIST_SAMPLES 20         /* ~2 s decision delay (persistence) */
#define SPO2_ALARM_BELOW 90
#define PRIO_SUPERVISOR 50
#define PRIO_ALARM_RT 60
#define PRIO_SENSOR 40
#define PRIO_WATCHDOG 40
#define PRIO_HOG 15
#define PRIO_ALARM_CONTROL 10
#define N_HOGS 2

typedef struct {
    volatile uint64_t seq;            /* sample sequence */
    volatile int hr;                  /* bpm */
    volatile int spo2;                /* percent */
    volatile uint64_t sample_ns;      /* CLOCK_MONOTONIC of sample */
    volatile uint64_t sensor_heartbeat_ns;
    volatile int sensor_pid;
    volatile int watchdog_pid;
    volatile int alarm_pid;
    volatile int watchdog_ok;
    volatile uint64_t forwarded;      /* alarms forwarded to staff */
    volatile uint64_t suppressed;     /* nuisance episodes suppressed */
    volatile uint64_t misses;         /* deadline misses */
    volatile double last_response_ms;
    volatile double worst_response_ms;
    volatile int restarts;
    volatile int control_mode;
    volatile double decision_delay_s; /* first low sample -> decision */
    volatile int state;               /* 0 MONITORING 1 ALARM 2 DOWN 3 RECOVERED */
    volatile uint64_t recovered_until_ns;
} dg_state_t;

static dg_state_t *st;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void set_priority(int prio) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        /* Non-fatal: dashboard still runs; note on stderr. */
        fprintf(stderr, "sched_setscheduler(%d): %s\n", prio, strerror(errno));
    }
}

static dg_state_t *open_state(int create) {
    int fd = shm_open(SHM_NAME, create ? (O_CREAT | O_RDWR) : O_RDWR, 0666);
    if (fd < 0) { perror("shm_open"); exit(1); }
    if (create && ftruncate(fd, sizeof(dg_state_t)) != 0) {
        perror("ftruncate"); exit(1);
    }
    void *p = mmap(NULL, sizeof(dg_state_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    close(fd);
    return (dg_state_t *)p;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}


/* ---------------- /dev/vitals resource manager ----------------
 * QNX message passing: the sensor write()s one sample struct per
 * 100 ms tick; the alarm read()s the latest sample. The resource
 * manager keeps only the newest sample (a monitor cares about now,
 * not history). Dashboard counters stay in shared memory. */
typedef struct {
    uint64_t seq;
    int hr;
    int spo2;
    uint64_t sample_ns;
} dg_sample_t;

static dg_sample_t latest_sample;
static iofunc_attr_t vitals_attr;

static int vitals_io_write(resmgr_context_t *ctp, io_write_t *msg,
                           void *ocb_p) {
    iofunc_ocb_t *ocb = ocb_p;
    int nbytes = msg->i.nbytes;
    if (nbytes >= (int)sizeof(dg_sample_t)) {
        resmgr_msgread(ctp, &latest_sample, sizeof(dg_sample_t),
                       sizeof(msg->i));
    }
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    if (msg->i.nbytes > 0) ocb->attr->flags |= IOFUNC_ATTR_MTIME;
    return _RESMGR_NPARTS(0);
}

static int vitals_io_read(resmgr_context_t *ctp, io_read_t *msg,
                          void *ocb_p) {
    iofunc_ocb_t *ocb = ocb_p;
    int nbytes = msg->i.nbytes;
    if (nbytes > (int)sizeof(dg_sample_t)) nbytes = sizeof(dg_sample_t);
    if (nbytes > 0) {
        MsgReply(ctp->rcvid, nbytes, &latest_sample, nbytes);
        ocb->offset += nbytes;
    } else {
        MsgReply(ctp->rcvid, 0, NULL, 0);
    }
    return _RESMGR_NOREPLY;
}

static int run_vitalsd(void) {
    set_priority(PRIO_SENSOR + 5);
    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }
    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = vitals_io_read;
    io_funcs.write = vitals_io_write;
    iofunc_attr_init(&vitals_attr, S_IFCHR | 0666, NULL, NULL);
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, "/dev/vitals", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &vitals_attr) < 0) {
        perror("resmgr_attach /dev/vitals");
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp) dispatch_handler(ctp);
    }
    return 0;
}

static int open_vitals(int flags) {
    int fd;
    for (int i = 0; i < 100; i++) {
        fd = open("/dev/vitals", flags);
        if (fd >= 0) return fd;
        sleep_ms(50);
    }
    perror("open /dev/vitals");
    exit(1);
}

/* ---------------- sensor ----------------
 * Simulated patient: baseline HR ~72, SpO2 ~97.
 * - Nuisance artifacts: brief SpO2 dips (1-3 samples) with unchanged HR,
 *   like a loose probe. These must be suppressed.
 * - Real episodes: sustained SpO2 fall to ~84 with rising HR for ~3 s,
 *   roughly every 15 s. These must be forwarded.
 */
static int run_sensor(void) {
    st = open_state(0);
    set_priority(PRIO_SENSOR);
    st->sensor_pid = getpid();
    int vfd = open_vitals(O_WRONLY);
    unsigned seed = (unsigned)(now_ns() ^ (uint64_t)getpid());
    uint64_t tick = 0;
    int artifact_left = 0;
    int episode_left = 0;
    for (;;) {
        tick++;
        int hr = 72 + (int)(rand_r(&seed) % 5) - 2;
        int spo2 = 97 + (int)(rand_r(&seed) % 3) - 1;

        if (episode_left == 0 && tick % 150 == 100) episode_left = 30;
        if (artifact_left == 0 && episode_left == 0 &&
            rand_r(&seed) % 40 == 0) {
            artifact_left = 1 + (int)(rand_r(&seed) % 3);
        }
        if (episode_left > 0) {
            spo2 = 84 + (int)(rand_r(&seed) % 3);
            hr = 104 + (int)(rand_r(&seed) % 6);
            episode_left--;
        } else if (artifact_left > 0) {
            spo2 = 82 + (int)(rand_r(&seed) % 5);   /* HR unchanged */
            artifact_left--;
        }
        dg_sample_t sample = { tick, hr, spo2, now_ns() };
        if (write(vfd, &sample, sizeof(sample)) < 0) perror("write /dev/vitals");
        st->hr = hr;
        st->spo2 = spo2;
        st->sample_ns = sample.sample_ns;
        st->sensor_heartbeat_ns = sample.sample_ns;
        st->seq = tick;
        sleep_ms(1000 / SAMPLE_HZ);
    }
    return 0;
}

/* ---------------- watchdog ---------------- */
static int run_watchdog(void) {
    st = open_state(0);
    set_priority(PRIO_WATCHDOG);
    st->watchdog_pid = getpid();
    for (;;) {
        uint64_t age_ms = (now_ns() - st->sensor_heartbeat_ns) / 1000000ull;
        st->watchdog_ok = (age_ms < 1000) ? 1 : 0;
        sleep_ms(200);
    }
    return 0;
}

/* ---------------- alarm + persistence filter ----------------
 * Forwards an alarm only when SpO2 stays below threshold for
 * PERSIST_SAMPLES consecutive samples AND HR is elevated
 * (cross-signal consistency). Brief dips that recover first are
 * counted as suppressed nuisance episodes.
 * Response time = from the moment persistence is satisfied
 * (timestamped by the sample that satisfied it) until this process
 * has processed and forwarded the alarm.
 */
static int run_alarm(void) {
    st = open_state(0);
    set_priority(st->control_mode ? PRIO_ALARM_CONTROL : PRIO_ALARM_RT);
    st->alarm_pid = getpid();
    int vfd = open_vitals(O_RDONLY);
    uint64_t last_seq = 0;
    int low_run = 0;
    bool in_episode = false;   /* forwarded, waiting for recovery */
    bool dip_open = false;     /* a low dip not yet classified */
    uint64_t first_low_ns = 0;
    for (;;) {
        dg_sample_t sample;
        if (read(vfd, &sample, sizeof(sample)) != (ssize_t)sizeof(sample)) {
            sleep_ms(2); continue;
        }
        if (sample.seq == last_seq) { sleep_ms(2); continue; }
        last_seq = sample.seq;
        int spo2 = sample.spo2;
        int hr = sample.hr;
        uint64_t sample_ns = sample.sample_ns;

        if (spo2 < SPO2_ALARM_BELOW) {
            if (!dip_open && !in_episode) { dip_open = true; first_low_ns = sample_ns; }
            low_run++;
            if (!in_episode && low_run >= PERSIST_SAMPLES && hr >= 95) {
                /* Delivery deadline clock: decision (this sample) ->
                 * actuation (alarm forwarded + state raised), measured
                 * inside the alarm path on one monotonic clock. The
                 * filter above ran inside this same path. */
                st->decision_delay_s =
                    (double)(sample_ns - first_low_ns) / 1e9;
                st->state = 1; /* ALARM: actuation */
                double resp_ms = (double)(now_ns() - sample_ns) / 1e6;
                st->forwarded++;
                st->last_response_ms = resp_ms;
                if (resp_ms > st->worst_response_ms)
                    st->worst_response_ms = resp_ms;
                if (resp_ms > DEADLINE_MS) st->misses++;
                in_episode = true;
                dip_open = false;
            }
        } else {
            if (dip_open && !in_episode) st->suppressed++;
            dip_open = false;
            in_episode = false;
            low_run = 0;
            if (st->state == 1) st->state = 0;
        }
    }
    return 0;
}

/* ---------------- CPU load ---------------- */
static int run_hog(void) {
    set_priority(PRIO_HOG);
    volatile double x = 1.0;
    for (;;) {
        uint64_t until = now_ns() + 140000000ull;  /* burn 140 ms */
        while (now_ns() < until) { x = x * 1.0000001 + 0.5; if (x > 1e12) x = 1.0; }
        sleep_ms(10);                              /* brief gap */
    }
    return 0;
}

/* ---------------- supervisor + dashboard ---------------- */
static pid_t spawn_mode(const char *self, const char *mode) {
    char *argv[] = { (char *)self, (char *)mode, NULL };
    pid_t pid;
    int rc = posix_spawn(&pid, self, NULL, NULL, argv, environ);
    if (rc != 0) {
        fprintf(stderr, "posix_spawn %s: %s\n", mode, strerror(rc));
        return -1;
    }
    return pid;
}

static void draw_dashboard(int control) {
    static const char *states[] = {
        "MONITORING", "ALARM", "COMPONENT DOWN", "RECOVERED" };
    int state = st->state;
    if (state == 2 && now_ns() > st->recovered_until_ns) state = 3;
    if (state == 3 && now_ns() > st->recovered_until_ns + 3000000000ull)
        state = 0;
    double headroom = DEADLINE_MS - st->worst_response_ms;
    printf("\033[H\033[2J");
    printf("============================================================\n");
    printf(" DEADLINE GUARDIAN  -  QNX 8.0 patient monitor\n");
    printf(" scenario: adult ICU bed 4, simulated HR/SpO2 (no real patient)\n");
    printf(" mode: %s\n", control ? "CONTROL (non-realtime alarm)"
                                  : "REALTIME (deadline contract)");
    if (control)
        printf(" control: alarm demoted below the 10 Hz writer + CPU load;\n"
               "          it loses preemption, so delivery misses show.\n");
    printf("------------------------------------------------------------\n");
    printf(" STATE: %s\n", states[state]);
    printf(" patient (context):  HR %3d bpm   SpO2 %3d %%\n", st->hr, st->spo2);
    printf(" filter: forward only if SpO2<90 persists ~2 s AND HR rises;\n"
           "         brief dips are nuisance and suppressed.\n");
    printf(" nuisance alarms suppressed: %llu\n",
           (unsigned long long)st->suppressed);
    printf(" alarms forwarded to staff:  %llu of %llu episodes\n",
           (unsigned long long)st->forwarded,
           (unsigned long long)(st->forwarded + st->suppressed));
    printf(" decision delay (persistence window): %.2f s\n",
           st->decision_delay_s);
    printf(" delivery deadline: %.0f ms window | last %.2f ms | worst %.2f ms"
           " | headroom %.2f ms\n",
           DEADLINE_MS, st->last_response_ms, st->worst_response_ms,
           headroom);
    printf(" processes: sensor pid %d | watchdog pid %d (%s) | alarm pid %d\n",
           st->sensor_pid, st->watchdog_pid,
           st->watchdog_ok ? "heartbeat ok" : "HEARTBEAT LOST",
           st->alarm_pid);
    printf(" supervisor restarts: %d\n", st->restarts);
    printf("------------------------------------------------------------\n");
    if (st->misses > 0)
        printf(" \033[1;31mDEADLINE MISS: %llu\033[0m\n",
               (unsigned long long)st->misses);
    else
        printf(" \033[1;32mDEADLINE MISS: 0\033[0m\n");
    printf("============================================================\n");
    fflush(stdout);
}

static int run_supervisor(const char *self, int control, int seconds, int kill_at) {
    shm_unlink(SHM_NAME);
    st = open_state(1);
    memset(st, 0, sizeof(*st));
    st->control_mode = control;
    st->sensor_heartbeat_ns = now_ns();
    /* Raise supervisor priority only AFTER spawning: children must not
     * inherit FIFO 50, or the CPU-load processes would starve us. */

    pid_t vitalsd = spawn_mode(self, "vitalsd");
    pid_t sensor = spawn_mode(self, "sensor");
    pid_t watchdog = spawn_mode(self, "watchdog");
    pid_t alarm = spawn_mode(self, "alarm");
    pid_t hogs[N_HOGS];
    for (int i = 0; i < N_HOGS; i++) hogs[i] = spawn_mode(self, "hog");
    set_priority(PRIO_SUPERVISOR);

    uint64_t start = now_ns();
    for (;;) {
        /* Restart sensor / watchdog / alarm if any of them died. */
        int status;
        pid_t dead;
        while ((dead = waitpid(-1, &status, WNOHANG)) > 0) {
            st->state = 2; /* COMPONENT DOWN */
            st->recovered_until_ns = now_ns() + 3000000000ull;
            if (dead == sensor) {
                sensor = spawn_mode(self, "sensor");
                st->restarts++;
            } else if (dead == watchdog) {
                watchdog = spawn_mode(self, "watchdog");
                st->restarts++;
            } else if (dead == vitalsd) {
                vitalsd = spawn_mode(self, "vitalsd");
                st->restarts++;
            } else if (dead == alarm) {
                alarm = spawn_mode(self, "alarm");
                st->restarts++;
            }
        }
        if (kill_at > 0 &&
            (now_ns() - start) / 1000000000ull >= (uint64_t)kill_at) {
            kill_at = 0;
            if (sensor > 0) kill(sensor, SIGKILL);
            if (watchdog > 0) kill(watchdog, SIGKILL);
        }
        draw_dashboard(control);
        if (seconds > 0 &&
            (now_ns() - start) / 1000000000ull >= (uint64_t)seconds) break;
        sleep_ms(1000);
    }
    pid_t all[] = { sensor, watchdog, alarm, vitalsd };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        if (all[i] > 0) kill(all[i], SIGKILL);
    for (int i = 0; i < N_HOGS; i++)
        if (hogs[i] > 0) kill(hogs[i], SIGKILL);
    printf("SUMMARY forwarded=%llu suppressed=%llu misses=%llu "
           "worst_response_ms=%.2f restarts=%d\n",
           (unsigned long long)st->forwarded,
           (unsigned long long)st->suppressed,
           (unsigned long long)st->misses,
           st->worst_response_ms, st->restarts);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
            "usage: %s supervisor [--control] [--seconds N]\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "vitalsd") == 0) return run_vitalsd();
    if (strcmp(argv[1], "sensor") == 0) return run_sensor();
    if (strcmp(argv[1], "watchdog") == 0) return run_watchdog();
    if (strcmp(argv[1], "alarm") == 0) return run_alarm();
    if (strcmp(argv[1], "hog") == 0) return run_hog();
    if (strcmp(argv[1], "supervisor") == 0) {
        int control = 0, seconds = 0, kill_at = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--control") == 0) control = 1;
            else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
                seconds = atoi(argv[++i]);
            else if (strcmp(argv[i], "--kill-at") == 0 && i + 1 < argc)
                kill_at = atoi(argv[++i]);
        }
        return run_supervisor(argv[0], control, seconds, kill_at);
    }
    fprintf(stderr, "unknown mode: %s\n", argv[1]);
    return 2;
}
