/* stock_log - record the stock system's own log while it works.
 *
 * The stock programs write their log (ANA_RetailMsg in libacua) to 16 rings in
 * a fixed piece of memory. kingdom.exe logs there, among others, the audio
 * messages it sends ("PUG:<source><destination><command>..."). This copies what
 * changes in that memory to files on the USB stick.
 *
 * Without [extra levels] it only reads: the memory is mapped without write
 * permission. With it (only 4000000 is accepted, which those audio messages
 * use) one word in the log's header is changed for a while, so that the stock
 * programs record that level too. ANA_RetailMsg reads the word on every call.
 * It lives in RAM only and is put back at the end, on a signal and on any
 * error. No stock program is contacted and nothing is sent on a vehicle bus.
 *
 * Usage: stock_log <output folder> [seconds [extra levels, hex]]
 * Output: changes.bin, records of struct rec followed by BLOCK bytes.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define LOG_PHYS 0x9fe20000u /* memory map entry 0x80 starts 0x20 bytes later */
#define LOG_LEN 0x10b000u
#define BLOCK 256u
#define LEVELS (0x20 + 0x58)  /* recorded if the level is in this word ... */
#define LEVELS2 (0x20 + 0x5c) /* ... or in this one */
#define FLAGS (0x20 + 0x37)   /* not 0: the stock system also saves or prints */
#define NORMAL_LEVELS 0xffe7u
#define ALLOWED 0x4000000u
/* Ring 15, 64 KB, takes levels 0x8000 and 0x4000000. */
#define RING15 0xba100u
#define RING15_END 0xca200u

#ifndef ON_MS
#define ON_MS 30000u /* leave the stock system alone while it starts */
#define OFF_MS 20000u /* before the end */
#endif
#define FAST_MS 100u
#define FULL_MS 2000u
#define QUEUE (16384u) /* records, about 4 MB */
#define MAX_BYTES (200u * 1024u * 1024u)

struct rec {
  unsigned magic; /* 0x31474f4c, "LOG1" */
  unsigned ms;    /* since the start */
  unsigned off;   /* from LOG_PHYS */
  unsigned char data[BLOCK];
};

static unsigned char last[LOG_LEN];
static unsigned char now[LOG_LEN];
static struct rec queue[QUEUE];
static unsigned q_in, q_out; /* counters; slot = counter % QUEUE */
static int q_end, q_failed;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static char path[256];

static volatile unsigned *levels; /* writable, only while changed */
static volatile unsigned added;   /* the bits that we set */
static volatile sig_atomic_t stop;

static void restore(void) {
  if (added != 0) {
    *levels &= ~added;
    added = 0;
  }
}

static void on_stop(int sig) {
  (void)sig;
  restore();
  stop = 1;
}

static void on_crash(int sig) {
  restore();
  signal(sig, SIG_DFL);
  raise(sig);
}

static unsigned ms_since(const struct timespec *t0) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (unsigned)((t.tv_sec - t0->tv_sec) * 1000 +
                    (t.tv_nsec - t0->tv_nsec) / 1000000);
}

static void *map_log(size_t len, int prot) {
#ifdef STOCK_LOG_TEST
  int fd = open(getenv("STOCK_LOG_FILE"), O_RDWR);
  void *p = mmap(0, len, prot, MAP_SHARED, fd, 0);
#else
  /* Same caching as the stock library, which maps it without PROT_NOCACHE. */
  void *p = mmap_device_memory(0, len, prot, 0, LOG_PHYS);
#endif
  return p == MAP_FAILED ? NULL : p;
}

/* Runs at low priority, so a slow stick does not hold up the recording. */
static void *writer(void *arg) {
  (void)arg;
  for (;;) {
    unsigned from, to, i;
    int end, bad = 0;
    FILE *f;

    pthread_mutex_lock(&q_lock);
    from = q_out;
    to = q_in;
    end = q_end;
    pthread_mutex_unlock(&q_lock);
    if (from == to) {
      if (end) {
        return NULL;
      }
      usleep(500 * 1000);
      continue;
    }
    /* Closed every time, so pulling the stick loses little. */
    f = fopen(path, "ab");
    if (f == NULL) {
      bad = errno;
    } else {
      for (i = from; i != to && bad == 0; i++) {
        if (fwrite(&queue[i % QUEUE], sizeof(struct rec), 1, f) != 1) {
          bad = errno != 0 ? errno : EIO;
        }
      }
      if (fclose(f) != 0 && bad == 0) {
        bad = errno;
      }
    }
    pthread_mutex_lock(&q_lock);
    q_out = to;
    q_failed = bad;
    pthread_mutex_unlock(&q_lock);
    if (bad != 0) {
      return NULL;
    }
    usleep(500 * 1000);
  }
}

/* Queue the changed blocks of one piece; 0 if they did not all fit. */
static int scan(const unsigned char *log, unsigned from, unsigned to,
                unsigned ms, int all, unsigned *blocks) {
  unsigned off, free_slots, in;

  memcpy(now + from, log + from, to - from);
  pthread_mutex_lock(&q_lock);
  in = q_in;
  free_slots = QUEUE - (q_in - q_out);
  pthread_mutex_unlock(&q_lock);
  for (off = from; off < to; off += BLOCK) {
    struct rec *r;
    if (!all && memcmp(now + off, last + off, BLOCK) == 0) {
      continue;
    }
    if (free_slots == 0) {
      break; /* not marked as seen: comes with a later pass */
    }
    free_slots--;
    r = &queue[in++ % QUEUE];
    r->magic = 0x31474f4cu;
    r->ms = ms;
    r->off = off;
    memcpy(r->data, now + off, BLOCK);
    memcpy(last + off, now + off, BLOCK);
    (*blocks)++;
  }
  pthread_mutex_lock(&q_lock);
  q_in = in;
  pthread_mutex_unlock(&q_lock);
  return off >= to;
}

static unsigned word(const unsigned char *log, unsigned off) {
  return *(const volatile unsigned *)(log + off);
}

int main(int argc, char **argv) {
  const unsigned char *log;
  struct timespec t0;
  struct sched_param sp;
  pthread_t th;
  sigset_t sigs;
  unsigned blocks = 0, pass = 0, limit, extra = 0, tried = 0, full = 0;
  unsigned said = 0, before = 0, late = 0;
  int failed = 0, rc = 0;

  if (argc < 2) {
    fprintf(stderr,
            "usage: stock_log <output folder> [seconds [extra levels, hex]]\n");
    return 2;
  }
  limit = (argc > 2 ? (unsigned)atoi(argv[2]) : 600u) * 1000u;
  if (argc > 3) {
    extra = (unsigned)strtoul(argv[3], NULL, 16);
    if (extra != ALLOWED || limit <= ON_MS + OFF_MS) {
      fprintf(stderr, "only level %x, and for longer than %u s\n", ALLOWED,
              (ON_MS + OFF_MS) / 1000);
      return 2;
    }
  }
  clock_gettime(CLOCK_MONOTONIC, &t0);
  log = map_log(LOG_LEN, PROT_READ);
  if (log == NULL) {
    printf("cannot map the log: %s\n", strerror(errno));
    return 1;
  }
  printf("levels 0x%08x 0x%08x flags 0x%02x\n", word(log, LEVELS),
         word(log, LEVELS2), log[FLAGS]);
  fflush(stdout);
  snprintf(path, sizeof(path), "%s/changes.bin", argv[1]);

  signal(SIGTERM, on_stop);
  signal(SIGINT, on_stop);
  signal(SIGHUP, on_stop);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGSEGV, on_crash);
  signal(SIGBUS, on_crash);
  signal(SIGILL, on_crash);
  signal(SIGFPE, on_crash);
  signal(SIGABRT, on_crash);
  atexit(restore);

  /* Only this thread takes the signals, and not while it changes the word. */
  sigemptyset(&sigs);
  sigaddset(&sigs, SIGTERM);
  sigaddset(&sigs, SIGINT);
  sigaddset(&sigs, SIGHUP);
  pthread_sigmask(SIG_BLOCK, &sigs, NULL);
  if (pthread_create(&th, NULL, writer, NULL) != 0) {
    printf("no writer thread\n");
    return 1;
  }
  pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
  /* The writer keeps the low priority we were started with. Just above the
   * stock programs (21), because one pass is short and a late one loses text. */
  memset(&sp, 0, sizeof(sp));
  sp.sched_priority = 22;
  if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != 0) {
    printf("recording at the priority we were started with\n");
  }

  while (!stop) {
    unsigned ms = ms_since(&t0), q;
    int fit;

    if (ms >= limit || blocks >= MAX_BYTES / sizeof(struct rec)) {
      break;
    }
    if (pass != 0 && ms - before > late) {
      late = ms - before;
    }
    before = ms;
    if (pass == 0 || ms - full >= FULL_MS) {
      fit = scan(log, 0, LOG_LEN, ms, pass == 0, &blocks);
      full = ms;
    } else {
      fit = scan(log, 0, BLOCK, ms, 0, &blocks) &&
            scan(log, RING15, RING15_END, ms, 0, &blocks);
    }

    pthread_mutex_lock(&q_lock);
    failed = q_failed;
    q = q_in - q_out;
    pthread_mutex_unlock(&q_lock);
    if (failed != 0) {
      restore();
      printf("cannot write %s: %s\n", path, strerror(failed));
      rc = 1;
      break;
    }
    if (added != 0 && (!fit || q > QUEUE * 3 / 4)) {
      restore();
      printf("%u s: extra levels off early, the stick is too slow\n",
             ms / 1000);
    }
    if (extra != 0 && !tried && ms >= ON_MS) {
      tried = 1;
      if (word(log, LEVELS) != NORMAL_LEVELS || word(log, LEVELS2) != 0 ||
          log[FLAGS] != 0) {
        printf("%u s: NOT changed, unexpected levels 0x%08x 0x%08x 0x%02x\n",
               ms / 1000, word(log, LEVELS), word(log, LEVELS2), log[FLAGS]);
      } else if ((levels = map_log(4096, PROT_READ | PROT_WRITE)) == NULL) {
        printf("%u s: NOT changed: %s\n", ms / 1000, strerror(errno));
      } else {
        levels += LEVELS / sizeof(*levels);
        pthread_sigmask(SIG_BLOCK, &sigs, NULL);
        added = extra;
        *levels |= extra;
        pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
        printf("%u s: extra levels on, now 0x%08x\n", ms / 1000,
               word(log, LEVELS));
      }
      fflush(stdout);
    }
    if (added != 0 && ms >= limit - OFF_MS) {
      restore();
      printf("%u s: extra levels off, now 0x%08x\n", ms / 1000,
             word(log, LEVELS));
      fflush(stdout);
    }
    if (pass == 0 || ms - said >= 10000) {
      said = ms;
      printf("%u s: pass %u, %u KB so far, %u waiting, longest gap %u ms\n",
             ms / 1000, pass, blocks * (unsigned)sizeof(struct rec) / 1024, q,
             late);
      fflush(stdout);
      late = 0;
    }
    pass++;
    usleep(FAST_MS * 1000);
  }
  restore();
  pthread_mutex_lock(&q_lock);
  q_end = 1;
  pthread_mutex_unlock(&q_lock);
  pthread_join(th, NULL);
  if (rc == 0 && q_failed != 0) {
    printf("cannot write %s: %s\n", path, strerror(q_failed));
    rc = 1;
  }
  printf("done: %u passes, %u KB, levels 0x%08x\n", pass,
         blocks * (unsigned)sizeof(struct rec) / 1024, word(log, LEVELS));
  return rc;
}
