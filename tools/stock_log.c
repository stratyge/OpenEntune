/* stock_log - record the stock system's own log while it works.
 *
 * The stock programs write their log (ANA_RetailMsg in libacua) to 16 rings in
 * a fixed piece of memory. kingdom.exe logs there, among others, the audio
 * messages it sends ("PUG:<source><destination><command>..."). This copies what
 * changes in that memory to files on the USB stick.
 *
 * It only reads: the memory is mapped without write permission, no stock
 * program is contacted, and nothing is sent on a vehicle bus.
 *
 * Usage: stock_log <output folder> [seconds]
 * Output: changes.bin, records of struct rec followed by BLOCK bytes.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define LOG_PHYS 0x9fe20000u /* memory map entry 0x80 starts 0x20 bytes later */
#define LOG_LEN 0x10b000u
#define BLOCK 256u
#define PASS_MS 400
#define MAX_BYTES (200u * 1024u * 1024u)

struct rec {
  unsigned magic; /* 0x31474f4c, "LOG1" */
  unsigned ms;    /* since the start */
  unsigned off;   /* from LOG_PHYS */
};

static unsigned char last[LOG_LEN];
static unsigned char now[LOG_LEN];

static unsigned ms_since(const struct timespec *t0) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (unsigned)((t.tv_sec - t0->tv_sec) * 1000 +
                    (t.tv_nsec - t0->tv_nsec) / 1000000);
}

static const unsigned char *map_log(void) {
#ifdef STOCK_LOG_TEST
  int fd = open(getenv("STOCK_LOG_FILE"), O_RDONLY);
  void *p = mmap(0, LOG_LEN, PROT_READ, MAP_SHARED, fd, 0);
#else
  /* Same caching as the stock library, which maps it without PROT_NOCACHE. */
  void *p = mmap_device_memory(0, LOG_LEN, PROT_READ, 0, LOG_PHYS);
#endif
  return p == MAP_FAILED ? NULL : (const unsigned char *)p;
}

int main(int argc, char **argv) {
  const unsigned char *log;
  struct timespec t0;
  char path[256];
  unsigned total = 0, pass = 0, limit;

  if (argc < 2) {
    fprintf(stderr, "usage: stock_log <output folder> [seconds]\n");
    return 2;
  }
  limit = (argc > 2 ? (unsigned)atoi(argv[2]) : 600u) * 1000u;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  log = map_log();
  if (log == NULL) {
    printf("cannot map the log: %s\n", strerror(errno));
    return 1;
  }
  /* Header at +0x20: which message levels are recorded. */
  printf("levels 0x%08x 0x%08x flags 0x%02x\n",
         *(const unsigned *)(log + 0x20 + 0x58),
         *(const unsigned *)(log + 0x20 + 0x5c), log[0x20 + 0x37]);
  fflush(stdout);
  snprintf(path, sizeof(path), "%s/changes.bin", argv[1]);

  while (ms_since(&t0) < limit && total < MAX_BYTES) {
    unsigned off, blocks = 0;
    struct rec r;
    FILE *f;

    memcpy(now, log, LOG_LEN);
    r.magic = 0x31474f4cu;
    r.ms = ms_since(&t0);
    /* Closed after every pass, so pulling the stick loses little. */
    f = fopen(path, "ab");
    if (f == NULL) {
      printf("cannot write %s: %s\n", path, strerror(errno));
      return 1;
    }
    for (off = 0; off < LOG_LEN; off += BLOCK) {
      if (pass != 0 && memcmp(now + off, last + off, BLOCK) == 0) {
        continue;
      }
      r.off = off;
      if (fwrite(&r, sizeof(r), 1, f) != 1 ||
          fwrite(now + off, BLOCK, 1, f) != 1) {
        printf("write failed: %s\n", strerror(errno));
        fclose(f);
        return 1;
      }
      blocks++;
    }
    if (fclose(f) != 0) {
      printf("write failed: %s\n", strerror(errno));
      return 1;
    }
    memcpy(last, now, LOG_LEN);
    total += blocks * (BLOCK + sizeof(r));
    if (pass % 25 == 0) {
      printf("%u s: pass %u, %u blocks, %u KB so far\n", r.ms / 1000, pass,
             blocks, total / 1024);
      fflush(stdout);
    }
    pass++;
    usleep(PASS_MS * 1000);
  }
  printf("done: %u passes, %u KB\n", pass, total / 1024);
  return 0;
}
