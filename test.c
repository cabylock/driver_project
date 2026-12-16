#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define PKT_MAGIC 0x53425031U
#define N_WRITERS 4
#define N_READERS 4

struct pkt {
  uint32_t magic;
  uint32_t wid;
  uint32_t len;
  uint32_t checksum;
  uint64_t seq;
  uint8_t data[40];
};

_Static_assert(sizeof(struct pkt) == 64, "pkt size");

struct delay_arg {
  int fd;
  int ms;
  int err;
};

static size_t g_cap = 4096;
static int g_stress_sec = 65;
static int g_failures = 0;

static size_t read_module_capacity(void) {
  FILE *f = fopen("/sys/module/sbpipe/parameters/capacity", "r");
  unsigned long val = 4096;

  if (f) {
    if (fscanf(f, "%lu", &val) != 1 || val == 0)
      val = 4096;
    fclose(f);
  }
  return (size_t)val;
}

static long long now_ms(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int check(int cond, const char *id, const char *msg) {
  int saved_errno = errno;

  if (!cond) {
    if (saved_errno != 0)
      fprintf(stderr, "[FAIL] %s: %s (errno=%d: %s)\n", id, msg, saved_errno,
              strerror(saved_errno));
    else
      fprintf(stderr, "[FAIL] %s: %s\n", id, msg);
    g_failures++;
    errno = 0;
    return 0;
  }
  errno = 0;
  return 1;
}

static void pass(const char *id, const char *desc) {
  printf("[PASS] %s: %s\n", id, desc);
  fflush(stdout);
}

static int xopen(const char *path, int flags, const char *id) {
  int fd = open(path, flags);
  check(fd >= 0, id, path);
  return fd;
}

static void *xmalloc(size_t sz, const char *id) {
  void *p = malloc(sz);
  check(p != NULL, id, "malloc");
  return p;
}

static void drain_fd(int fd) {
  char tmp[256];
  while (read(fd, tmp, sizeof(tmp)) > 0)
    ;
}

static uint32_t pkt_calc_checksum(const struct pkt *p) {
  uint32_t c =
      p->magic ^ p->wid ^ p->len ^ (uint32_t)p->seq ^ (uint32_t)(p->seq >> 32);
  size_t data_len = p->len - offsetof(struct pkt, data);

  for (size_t i = 0; i < data_len; i++)
    c = (c * 131U) ^ p->data[i];
  return c;
}

static void pkt_init(struct pkt *p, uint32_t wid, uint32_t len, uint64_t seq) {
  size_t data_len = len - offsetof(struct pkt, data);

  p->magic = PKT_MAGIC;
  p->wid = wid;
  p->len = len;
  p->seq = seq;
  for (size_t i = 0; i < data_len; i++)
    p->data[i] = (uint8_t)(seq + wid + i);
  p->checksum = pkt_calc_checksum(p);
}

static int pkt_valid(const struct pkt *p) {
  size_t data_len;

  if (p->magic != PKT_MAGIC || p->wid >= N_WRITERS ||
      p->len < offsetof(struct pkt, data) || p->len > sizeof(*p))
    return 0;
  data_len = p->len - offsetof(struct pkt, data);
  for (size_t i = 0; i < data_len; i++) {
    if (p->data[i] != (uint8_t)(p->seq + p->wid + i))
      return 0;
  }
  return p->checksum == pkt_calc_checksum(p);
}

static void *delayed_writer(void *arg) {
  struct delay_arg *a = arg;
  usleep((useconds_t)a->ms * 1000);
  a->err = (write(a->fd, "WAKEUP", 6) != 6);
  return NULL;
}

static void *delayed_reader(void *arg) {
  struct delay_arg *a = arg;
  char tmp[128];
  usleep((useconds_t)a->ms * 1000);
  a->err = (read(a->fd, tmp, sizeof(tmp)) != sizeof(tmp));
  return NULL;
}

static void *delayed_close(void *arg) {
  struct delay_arg *a = arg;
  usleep((useconds_t)a->ms * 1000);
  close(a->fd);
  return NULL;
}

static void tc01_devices_and_capacity(void) {
  const char *id = "TC-01";
  int fd0 = xopen(DEV0, O_RDWR | O_NONBLOCK, id);
  int fd1 = xopen(DEV1, O_RDWR | O_NONBLOCK, id);
  unsigned char *wbuf = xmalloc(g_cap, id);
  unsigned char *rbuf = xmalloc(g_cap, id);
  char rmsg[16] = {0};
  size_t total = 0;
  ssize_t n;
  int ok = 1;

  if (fd0 < 0 || fd1 < 0 || !wbuf || !rbuf)
    goto out;
  for (size_t i = 0; i < g_cap; i++)
    wbuf[i] = (unsigned char)i;

  while (total < g_cap && (n = write(fd0, wbuf + total, g_cap - total)) > 0)
    total += (size_t)n;
  ok &= check(total == g_cap, id, "fill dev0");
  errno = 0;
  ok &= check(write(fd0, "x", 1) == -1 && errno == EAGAIN, id, "dev0 full");

  ok &= check(write(fd1, "indep", 5) == 5, id, "write dev1");
  ok &=
      check(read(fd1, rmsg, sizeof(rmsg)) == 5 && memcmp(rmsg, "indep", 5) == 0,
            id, "read dev1");

  total = 0;
  while (total < g_cap && (n = read(fd0, rbuf + total, g_cap - total)) > 0)
    total += (size_t)n;
  ok &=
      check(total == g_cap && memcmp(rbuf, wbuf, g_cap) == 0, id, "drain dev0");
  if (ok)
    pass(id, "independent devices and capacity");
out:
  if (fd0 >= 0)
    close(fd0);
  if (fd1 >= 0)
    close(fd1);
  free(wbuf);
  free(rbuf);
}

static void tc02_stream_lseek(void) {
  const char *id = "TC-02";
  int fd = xopen(DEV0, O_RDWR, id);

  if (fd < 0)
    return;
  errno = 0;
  if (check(lseek(fd, 0, SEEK_SET) == (off_t)-1 && errno == ESPIPE, id,
            "lseek ESPIPE"))
    pass(id, "lseek returns ESPIPE");
  close(fd);
}

static void tc03_read_fifo_wrap_delete(void) {
  const char *id = "TC-03";
  size_t half = g_cap / 2, chunk = (g_cap * 3) / 4, got = 0;
  int read_fd = xopen(DEV0, O_RDONLY, id);
  int write_fd = xopen(DEV0, O_WRONLY, id);
  unsigned char *a = xmalloc(chunk, id);
  unsigned char *b = xmalloc(chunk, id);
  unsigned char *out = xmalloc(chunk, id);
  ssize_t n;
  int ok = 1;

  if (read_fd < 0 || write_fd < 0 || !a || !b || !out)
    goto out;
  for (size_t i = 0; i < chunk; i++) {
    a[i] = (unsigned char)(i + 1);
    b[i] = (unsigned char)(i + 77);
  }

  ok &= check(write(write_fd, a, chunk) == (ssize_t)chunk, id, "write A");
  while (got < half && (n = read(read_fd, out + got, half - got)) > 0)
    got += (size_t)n;
  ok &=
      check(got == half && memcmp(out, a, half) == 0, id, "read first half A");

  ok &= check(write(write_fd, b, chunk) == (ssize_t)chunk, id, "write wrap B");
  got = 0;
  while (got < chunk - half &&
         (n = read(read_fd, out + got, (chunk - half) - got)) > 0)
    got += (size_t)n;
  ok &= check(got == chunk - half && memcmp(out, a + half, chunk - half) == 0,
              id, "read rest A");

  got = 0;
  while (got < chunk && (n = read(read_fd, out + got, chunk - got)) > 0)
    got += (size_t)n;
  ok &= check(got == chunk && memcmp(out, b, chunk) == 0, id, "read wrap B");

  close(write_fd);
  write_fd = -1;
  ok &= check(read(read_fd, out, 16) == 0, id, "deleted after read");
  if (ok)
    pass(id, "read FIFO order, wrap-around, and delete");
out:
  if (write_fd >= 0)
    close(write_fd);
  if (read_fd >= 0)
    close(read_fd);
  free(a);
  free(b);
  free(out);
}

static void tc04_read_blocks_until_data(void) {
  const char *id = "TC-04";
  int read_fd = xopen(DEV0, O_RDONLY, id);
  int write_fd = xopen(DEV0, O_WRONLY, id);
  struct delay_arg arg = {.fd = write_fd, .ms = 150, .err = 0};
  pthread_t thread;
  char buf[16];
  long long t0, dt;
  ssize_t n;
  int ok = 1;

  if (read_fd < 0 || write_fd < 0)
    goto out;
  pthread_create(&thread, NULL, delayed_writer, &arg);
  t0 = now_ms();
  n = read(read_fd, buf, sizeof(buf));
  dt = now_ms() - t0;
  pthread_join(thread, NULL);

  ok &= check(!arg.err, id, "writer thread");
  ok &= check(n == 6 && memcmp(buf, "WAKEUP", 6) == 0, id, "read data");
  ok &= check(dt >= 100, id, "blocked time");
  if (ok)
    pass(id, "read sleeps when empty and wakes on write");
out:
  if (write_fd >= 0)
    close(write_fd);
  if (read_fd >= 0)
    close(read_fd);
}

static void tc05_read_eof_no_writers(void) {
  const char *id = "TC-05";
  int read_fd = xopen(DEV0, O_RDONLY, id);
  int write_fd;
  char buf[16];
  pthread_t thread;
  struct delay_arg arg;
  long long t0, dt;
  ssize_t n;
  int ok = 1;

  if (read_fd < 0)
    return;
  ok &= check(read(read_fd, buf, sizeof(buf)) == 0, id, "immediate EOF");
  close(read_fd);

  read_fd = xopen(DEV0, O_RDONLY, id);
  write_fd = xopen(DEV0, O_WRONLY, id);
  if (read_fd < 0 || write_fd < 0)
    goto out;
  arg = (struct delay_arg){.fd = write_fd, .ms = 150, .err = 0};
  pthread_create(&thread, NULL, delayed_close, &arg);
  t0 = now_ms();
  n = read(read_fd, buf, sizeof(buf));
  dt = now_ms() - t0;
  pthread_join(thread, NULL);

  ok &= check(n == 0 && dt >= 100, id, "sleep until last writer close");
  if (ok)
    pass(id, "read returns 0 (EOF) when no writers");
out:
  if (read_fd >= 0)
    close(read_fd);
}

static void tc06_write_partial_when_space_available(void) {
  const char *id = "TC-06";
  int fd = xopen(DEV0, O_RDWR, id);
  unsigned char *buf = xmalloc(g_cap, id);
  size_t space = g_cap > 100 ? 100 : g_cap / 4;
  size_t prefill = g_cap - space, got = 0;
  ssize_t n;
  int ok = 1;

  if (fd < 0 || !buf)
    goto out;
  memset(buf, 'P', g_cap);
  ok &= check(write(fd, buf, prefill) == (ssize_t)prefill, id, "prefill");
  ok &= check(write(fd, buf, g_cap) == (ssize_t)space, id,
              "store max free space");
  while (got < g_cap && (n = read(fd, buf, g_cap - got)) > 0)
    got += (size_t)n;
  ok &= check(got == g_cap, id, "drain");
  if (ok)
    pass(id, "write stores as many bytes as possible");
out:
  if (fd >= 0)
    close(fd);
  free(buf);
}

static void tc07_write_blocks_when_full(void) {
  const char *id = "TC-07";
  int read_fd = xopen(DEV0, O_RDONLY, id);
  int write_fd = xopen(DEV0, O_WRONLY, id);
  unsigned char *buf = xmalloc(g_cap, id);
  struct delay_arg arg = {.fd = read_fd, .ms = 150, .err = 0};
  pthread_t thread;
  long long t0, dt;
  ssize_t n;
  int ok = 1;

  if (read_fd < 0 || write_fd < 0 || !buf)
    goto out;
  memset(buf, 'F', g_cap);
  ok &= check(write(write_fd, buf, g_cap) == (ssize_t)g_cap, id, "fill");

  pthread_create(&thread, NULL, delayed_reader, &arg);
  t0 = now_ms();
  n = write(write_fd, buf, 64);
  dt = now_ms() - t0;
  pthread_join(thread, NULL);

  ok &= check(!arg.err && n == 64 && dt >= 100, id, "write woke after read");
  if (ok)
    pass(id, "write sleeps when full until space freed");
out:
  if (write_fd >= 0)
    close(write_fd);
  if (read_fd >= 0) {
    drain_fd(read_fd);
    close(read_fd);
  }
  free(buf);
}

struct tc08_arg {
  int wid;
  int fd;
};

static void *tc08_writer(void *arg) {
  struct tc08_arg *wa = arg;
  struct pkt p;

  for (uint64_t seq = 0; seq < 1000; seq++) {
    uint32_t len = (seq & 1) ? 64 : 24;
    pkt_init(&p, (uint32_t)wa->wid, len, seq);
    if (write(wa->fd, &p, len) != (ssize_t)len) {
      close(wa->fd);
      return (void *)1;
    }
  }
  close(wa->fd);
  return NULL;
}

static void tc08_atomic_write_le64(void) {
  const char *id = "TC-08";
  int read_fd = xopen(DEV0, O_RDONLY, id);
  pthread_t th[N_WRITERS];
  struct tc08_arg wargs[N_WRITERS];
  uint64_t next_seq[N_WRITERS] = {0};
  uint8_t stream[128];
  size_t have = 0;
  int ok = 1;

  if (read_fd < 0)
    return;
  for (int i = 0; i < N_WRITERS; i++) {
    wargs[i].wid = i;
    wargs[i].fd = xopen(DEV0, O_WRONLY, id);
    if (wargs[i].fd < 0) {
      for (int j = 0; j < i; j++)
        close(wargs[j].fd);
      close(read_fd);
      return;
    }
  }
  for (int i = 0; i < N_WRITERS; i++)
    pthread_create(&th[i], NULL, tc08_writer, &wargs[i]);

  for (;;) {
    ssize_t n = read(read_fd, stream + have, 19);
    if (n <= 0) {
      ok &= check(n == 0, id, "read error");
      break;
    }
    if (!ok)
      continue;
    have += (size_t)n;
    size_t pos = 0;
    while (have - pos >= offsetof(struct pkt, data)) {
      struct pkt p;
      memcpy(&p, stream + pos, offsetof(struct pkt, data));
      if (p.magic != PKT_MAGIC || p.wid >= N_WRITERS ||
          p.len < offsetof(struct pkt, data) || p.len > sizeof(p)) {
        ok = check(0, id, "header corrupted (interleaved)");
        have = 0;
        break;
      }
      if (have - pos < p.len)
        break;
      memcpy(&p, stream + pos, p.len);
      if (!pkt_valid(&p) || p.seq != next_seq[p.wid]) {
        ok = check(0, id, "packet corrupted or out of order");
        have = 0;
        break;
      }
      next_seq[p.wid]++;
      pos += p.len;
    }
    if (pos > 0 && ok) {
      memmove(stream, stream + pos, have - pos);
      have -= pos;
    }
  }

  for (int i = 0; i < N_WRITERS; i++) {
    void *ret = NULL;
    pthread_join(th[i], &ret);
    ok &= check(ret == NULL && next_seq[i] == 1000, id, "writer count");
  }
  ok &= check(have == 0, id, "trailing bytes");
  close(read_fd);
  if (ok)
    pass(id, "atomic <=64-byte writes never interleave");
}

static void tc09_nonblock_eagain(void) {
  const char *id = "TC-09";
  int read_fd = xopen(DEV0, O_RDONLY | O_NONBLOCK, id);
  int write_fd = xopen(DEV0, O_WRONLY | O_NONBLOCK, id);
  unsigned char *buf = xmalloc(g_cap, id);
  int ok = 1;

  if (read_fd < 0 || write_fd < 0 || !buf)
    goto out;
  memset(buf, 'N', g_cap);

  errno = 0;
  ok &= check(read(read_fd, buf, 16) == -1 && errno == EAGAIN, id,
              "nonblock empty read");
  ok &= check(write(write_fd, buf, g_cap) == (ssize_t)g_cap, id, "fill");
  errno = 0;
  ok &= check(write(write_fd, buf, 64) == -1 && errno == EAGAIN, id,
              "nonblock full write");

  ok &= check(read(read_fd, buf, 10) == 10, id, "drain 10");
  errno = 0;
  ok &= check(write(write_fd, buf, 32) == -1 && errno == EAGAIN, id,
              "nonblock <=64 partial");

  drain_fd(read_fd);
  close(write_fd);
  write_fd = -1;
  ok &= check(read(read_fd, buf, 16) == 0, id, "nonblock EOF");
  if (ok)
    pass(id, "O_NONBLOCK returns -EAGAIN when would sleep");
out:
  if (write_fd >= 0)
    close(write_fd);
  if (read_fd >= 0)
    close(read_fd);
  free(buf);
}

static void sig_noop(int sig) { (void)sig; }

struct sig_arg {
  int fd;
  int is_write;
  ssize_t ret;
  int err;
};

static void *sig_worker(void *arg) {
  struct sig_arg *sa = arg;
  char buf[64];

  memset(buf, 'S', sizeof(buf));
  errno = 0;
  sa->ret = sa->is_write ? write(sa->fd, buf, sizeof(buf))
                         : read(sa->fd, buf, sizeof(buf));
  sa->err = errno;
  return NULL;
}

static void tc10_signal_erestartsys(void) {
  const char *id = "TC-10";
  struct sigaction sa_new = {0}, sa_old;
  int read_fd = xopen(DEV0, O_RDONLY, id);
  int write_fd = xopen(DEV0, O_WRONLY, id);
  unsigned char *buf = xmalloc(g_cap, id);
  pthread_t thread;
  struct sig_arg sig;
  int ok = 1;

  sa_new.sa_handler = sig_noop;
  sigemptyset(&sa_new.sa_mask);
  sigaction(SIGUSR1, &sa_new, &sa_old);
  if (read_fd < 0 || write_fd < 0 || !buf)
    goto out;

  sig = (struct sig_arg){.fd = read_fd, .is_write = 0};
  pthread_create(&thread, NULL, sig_worker, &sig);
  usleep(80000);
  pthread_kill(thread, SIGUSR1);
  pthread_join(thread, NULL);
  ok &= check(sig.ret == -1 && sig.err == EINTR, id, "read signal");

  memset(buf, 'X', g_cap);
  ok &= check(write(write_fd, buf, g_cap) == (ssize_t)g_cap, id, "fill");
  sig = (struct sig_arg){.fd = write_fd, .is_write = 1};
  pthread_create(&thread, NULL, sig_worker, &sig);
  usleep(80000);
  pthread_kill(thread, SIGUSR1);
  pthread_join(thread, NULL);
  ok &= check(sig.ret == -1 && sig.err == EINTR, id, "write signal");

  if (ok)
    pass(id, "signal while sleeping returns -ERESTARTSYS (EINTR)");
out:
  if (write_fd >= 0)
    close(write_fd);
  if (read_fd >= 0) {
    drain_fd(read_fd);
    close(read_fd);
  }
  free(buf);
  sigaction(SIGUSR1, &sa_old, NULL);
}

static void tc11_efault_buffer_unchanged(void) {
  const char *id = "TC-11";
  int fd = xopen(DEV0, O_RDWR | O_NONBLOCK, id);
  long page_size = sysconf(_SC_PAGESIZE);
  char *mem = MAP_FAILED, *edge;
  char out[16] = {0};
  int ok = 1;

  if (fd < 0)
    return;
  mem = mmap(NULL, (size_t)page_size * 2, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (!check(mem != MAP_FAILED, id, "mmap"))
    goto out;
  ok &= check(mprotect(mem + page_size, (size_t)page_size, PROT_NONE) == 0, id,
              "mprotect");
  edge = mem + page_size - 4;
  memcpy(edge, "ABCD", 4);

  ok &= check(write(fd, "SAFE_DATA", 9) == 9, id, "write SAFE_DATA");
  errno = 0;
  ok &= check(syscall(SYS_write, fd, NULL, 16) == -1 && errno == EFAULT, id,
              "write NULL EFAULT");
  errno = 0;
  ok &= check(syscall(SYS_read, fd, (void *)0x1, 4) == -1 && errno == EFAULT,
              id, "read bad ptr EFAULT");
  ok &=
      check(read(fd, out, sizeof(out)) == 9 && memcmp(out, "SAFE_DATA", 9) == 0,
            id, "buffer unchanged after EFAULT");

  ok &= check(write(fd, "12345678", 8) == 8, id, "write 8");
  errno = 0;
  ok &= check(read(fd, edge, 8) == -1 && errno == EFAULT, id,
              "partial read EFAULT");
  memset(out, 0, sizeof(out));
  ok &=
      check(read(fd, out, sizeof(out)) == 8 && memcmp(out, "12345678", 8) == 0,
            id, "buffer unchanged after partial read");
  errno = 0;
  ok &= check(write(fd, edge, 8) == -1 && errno == EFAULT, id,
              "partial write EFAULT");
  errno = 0;
  ok &= check(read(fd, out, sizeof(out)) == -1 && errno == EAGAIN, id,
              "no partial write leaked");

  if (ok)
    pass(id, "invalid user pointer returns -EFAULT and buffer unchanged");
out:
  if (mem != MAP_FAILED)
    munmap(mem, (size_t)page_size * 2);
  close(fd);
}

static void tc12_poll_all_states(void) {
  const char *id = "TC-12";
  int read_fd = xopen(DEV0, O_RDONLY | O_NONBLOCK, id);
  int write_fd = xopen(DEV0, O_WRONLY | O_NONBLOCK, id);
  unsigned char *buf = xmalloc(g_cap, id);
  struct pollfd fds[2];
  struct delay_arg arg;
  pthread_t thread;
  int ok = 1;

  if (read_fd < 0 || write_fd < 0 || !buf)
    goto out;
  memset(buf, 'L', g_cap);
  fds[0] = (struct pollfd){.fd = read_fd, .events = POLLIN};
  fds[1] = (struct pollfd){.fd = write_fd, .events = POLLOUT};

  ok &= check(poll(fds, 2, 0) == 1 && !fds[0].revents &&
                  (fds[1].revents & POLLOUT),
              id, "empty");
  ok &= check(write(write_fd, "HELLO", 5) == 5, id, "write HELLO");
  ok &= check(poll(fds, 2, 0) == 2 && (fds[0].revents & POLLIN) &&
                  (fds[1].revents & POLLOUT),
              id, "partial");
  ok &= check(write(write_fd, buf, g_cap - 5) == (ssize_t)(g_cap - 5), id,
              "fill");
  ok &= check(poll(fds, 2, 0) == 1 && (fds[0].revents & POLLIN) &&
                  !fds[1].revents,
              id, "full");

  arg = (struct delay_arg){.fd = read_fd, .ms = 100, .err = 0};
  pthread_create(&thread, NULL, delayed_reader, &arg);
  ok &= check(poll(&fds[1], 1, 1000) == 1 && (fds[1].revents & POLLOUT), id,
              "wake POLLOUT");
  pthread_join(thread, NULL);
  ok &= check(!arg.err, id, "reader thread for POLLOUT");

  drain_fd(read_fd);
  arg = (struct delay_arg){.fd = write_fd, .ms = 100, .err = 0};
  pthread_create(&thread, NULL, delayed_writer, &arg);
  ok &= check(poll(&fds[0], 1, 1000) == 1 && (fds[0].revents & POLLIN), id,
              "wake POLLIN");
  pthread_join(thread, NULL);
  ok &= check(!arg.err, id, "writer thread for POLLIN");

  drain_fd(read_fd);
  close(write_fd);
  write_fd = -1;
  ok &= check(poll(&fds[0], 1, 0) == 1 && (fds[0].revents & POLLHUP), id,
              "POLLHUP");
  if (ok)
    pass(id, "poll reports readable/writable/HUP");
out:
  if (write_fd >= 0)
    close(write_fd);
  if (read_fd >= 0)
    close(read_fd);
  free(buf);
}

struct stress_state {
  int stop;
  uint64_t sent[N_WRITERS];
  uint64_t recv[N_WRITERS];
  uint64_t *bitmap[N_WRITERS];
  size_t cap_words[N_WRITERS];
  pthread_mutex_t lock;
  int err;
};

struct st_arg {
  struct stress_state *st;
  int idx;
  int fd;
};

static int mark_seq(struct stress_state *st, uint32_t wid, uint64_t seq) {
  size_t word = (size_t)(seq >> 6);
  uint64_t bit = 1ULL << (seq & 63U);

  if (word >= st->cap_words[wid]) {
    size_t new_cap = st->cap_words[wid] ? st->cap_words[wid] : 1024;
    while (new_cap <= word)
      new_cap *= 2;
    uint64_t *new_buf = realloc(st->bitmap[wid], new_cap * sizeof(uint64_t));
    if (!new_buf)
      return -1;
    memset(new_buf + st->cap_words[wid], 0,
           (new_cap - st->cap_words[wid]) * sizeof(uint64_t));
    st->bitmap[wid] = new_buf;
    st->cap_words[wid] = new_cap;
  }
  if (st->bitmap[wid][word] & bit)
    return 1;
  st->bitmap[wid][word] |= bit;
  st->recv[wid]++;
  return 0;
}

static void *stress_writer(void *arg) {
  struct st_arg *wa = arg;
  struct stress_state *st = wa->st;
  uint64_t seq = 0;

  while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n(&st->err, __ATOMIC_RELAXED)) {
    struct pkt p;
    pkt_init(&p, (uint32_t)wa->idx, sizeof(p), seq);
    if (write(wa->fd, &p, sizeof(p)) != sizeof(p)) {
      __sync_lock_test_and_set(&st->err, 2);
      break;
    }
    seq++;
  }
  st->sent[wa->idx] = seq;
  close(wa->fd);
  return NULL;
}

static void *stress_reader(void *arg) {
  struct st_arg *ra = arg;
  struct stress_state *st = ra->st;
  struct pkt p;

  for (;;) {
    ssize_t n = read(ra->fd, &p, sizeof(p));
    if (n == 0)
      break;
    if (n < 0) {
      __sync_lock_test_and_set(&st->err, 3);
      break;
    }
    if (__atomic_load_n(&st->err, __ATOMIC_RELAXED))
      continue;
    if (n != sizeof(p) || !pkt_valid(&p)) {
      __sync_lock_test_and_set(&st->err, 4);
      continue;
    }
    pthread_mutex_lock(&st->lock);
    int r = mark_seq(st, p.wid, p.seq);
    pthread_mutex_unlock(&st->lock);
    if (r != 0)
      __sync_lock_test_and_set(&st->err, r < 0 ? 5 : 6);
  }
  close(ra->fd);
  return NULL;
}

static void tc13_stress_test(void) {
  const char *env_id = getenv("SBPIPE_TC_ID");
  const char *id = (env_id && *env_id) ? env_id : "TC-13";
  struct stress_state st = {0};
  pthread_t writers[N_WRITERS], readers[N_READERS];
  struct st_arg wargs[N_WRITERS], rargs[N_READERS];
  uint64_t total_sent = 0, total_recv = 0;
  int ok = 1;

  pthread_mutex_init(&st.lock, NULL);
  for (int i = 0; i < N_READERS; i++) {
    rargs[i] =
        (struct st_arg){.st = &st, .idx = i, .fd = xopen(DEV0, O_RDONLY, id)};
    if (rargs[i].fd < 0) {
      for (int j = 0; j < i; j++)
        close(rargs[j].fd);
      pthread_mutex_destroy(&st.lock);
      return;
    }
  }

  for (int i = 0; i < N_WRITERS; i++) {
    wargs[i] =
        (struct st_arg){.st = &st, .idx = i, .fd = xopen(DEV0, O_WRONLY, id)};
    if (wargs[i].fd < 0) {
      for (int j = 0; j < i; j++)
        close(wargs[j].fd);
      for (int j = 0; j < N_READERS; j++)
        close(rargs[j].fd);
      pthread_mutex_destroy(&st.lock);
      return;
    }
  }
  for (int i = 0; i < N_WRITERS; i++)
    pthread_create(&writers[i], NULL, stress_writer, &wargs[i]);
  for (int i = 0; i < N_READERS; i++)
    pthread_create(&readers[i], NULL, stress_reader, &rargs[i]);

  printf("[INFO] %s: running %d writers + %d readers for %d s...\n", id,
         N_WRITERS, N_READERS, g_stress_sec);
  fflush(stdout);
  sleep((unsigned int)g_stress_sec);
  __atomic_store_n(&st.stop, 1, __ATOMIC_RELEASE);

  for (int i = 0; i < N_WRITERS; i++)
    pthread_join(writers[i], NULL);
  for (int i = 0; i < N_READERS; i++)
    pthread_join(readers[i], NULL);

  ok &= check(st.err == 0, id,
              "data corruption / duplicate / io error in stress");
  for (int w = 0; w < N_WRITERS; w++) {
    total_sent += st.sent[w];
    total_recv += st.recv[w];
    ok &= check(st.sent[w] == st.recv[w], id, "sent != recv");
    for (uint64_t s = 0; s < st.sent[w]; s++) {
      if ((s >> 6) >= st.cap_words[w] ||
          !(st.bitmap[w][s >> 6] & (1ULL << (s & 63U)))) {
        ok = check(0, id, "missing packet seq");
        break;
      }
    }
    free(st.bitmap[w]);
  }
  pthread_mutex_destroy(&st.lock);

  if (ok) {
    printf("[PASS] %s: %dW/%dR %ds verified %llu packets (%llu bytes) exactly "
           "once\n",
           id, N_WRITERS, N_READERS, g_stress_sec,
           (unsigned long long)total_sent,
           (unsigned long long)(total_recv * sizeof(struct pkt)));
    fflush(stdout);
  }
}

struct test_case {
  const char *name;
  void (*fn)(void);
};

static const struct test_case TESTS[] = {
    {"tc01", tc01_devices_and_capacity},
    {"tc02", tc02_stream_lseek},
    {"tc03", tc03_read_fifo_wrap_delete},
    {"tc04", tc04_read_blocks_until_data},
    {"tc05", tc05_read_eof_no_writers},
    {"tc06", tc06_write_partial_when_space_available},
    {"tc07", tc07_write_blocks_when_full},
    {"tc08", tc08_atomic_write_le64},
    {"tc09", tc09_nonblock_eagain},
    {"tc10", tc10_signal_erestartsys},
    {"tc11", tc11_efault_buffer_unchanged},
    {"tc12", tc12_poll_all_states},
    {"tc13", tc13_stress_test},
};

static void on_alarm(int sig) {
  static const char msg[] = "[FAIL] test timed out (possible lost wakeup)\n";
  ssize_t r;

  (void)sig;
  r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
  (void)r;
  _exit(1);
}

static void run_test_case(const struct test_case *tc) {
  unsigned int timeout =
      (tc->fn == tc13_stress_test)
          ? (unsigned int)(g_stress_sec > 0 ? g_stress_sec : 0) + 30U
          : 30U;

  errno = 0;
  alarm(timeout);
  tc->fn();
  alarm(0);
}

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "all";
  size_t count = sizeof(TESTS) / sizeof(TESTS[0]);
  struct sigaction sa_alrm = {0};

  sa_alrm.sa_handler = on_alarm;
  sigemptyset(&sa_alrm.sa_mask);
  sigaction(SIGALRM, &sa_alrm, NULL);

  g_cap = read_module_capacity();
  if (argc > 2)
    g_stress_sec = atoi(argv[2]);

  if (strcmp(mode, "all") == 0) {
    for (size_t i = 0; i < count; i++)
      run_test_case(&TESTS[i]);
    return g_failures ? 1 : 0;
  }

  for (size_t i = 0; i < count; i++) {
    if (strcmp(mode, TESTS[i].name) == 0) {
      run_test_case(&TESTS[i]);
      return g_failures ? 1 : 0;
    }
  }

  fprintf(stderr, "Usage: %s [all|tc01..tc13] [stress_sec]\n", argv[0]);
  return 1;
}
