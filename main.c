// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 ElysiumNet
// ElysiumNet.elf: loads ElysiumNet.prx into one game, beside whatever HEN is running.
// pt.c and pt.h are by John Törnblom; the two code stubs come from LiteHEN-NG / onionHEN.
//
// This program is free software; you can redistribute it and/or modify it under the terms of the
// GNU General Public License, version 3 or (at your option) any later version. It comes WITHOUT ANY
// WARRANTY. See the file COPYING.
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include "pt.h"

int sceKernelGetAppInfo(pid_t pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

// 1 writes /data/ElysiumNet/debug.log. Keep at 0 for release.
#ifndef ELYSIUMNET_DEBUG
#define ELYSIUMNET_DEBUG 0
#endif

#define TITLE "PPSA34502"
#define HOME "/data/ElysiumNet"
#define RUN HOME "/run"
#define SETTLE_SECONDS 3
#define LOAD_TIMEOUT_MS 30000
#define REGION 0x20000
#define STATUS_PORT 9057
#define PAGE 0x4000

// Installed by the ElysiumNet app.
static const char *const plugins[] = {
    HOME "/ElysiumNet.prx",
};
// Title ids, one per line, that start without the plugin. Written by the ElysiumNet app.
#define OFF_LIST HOME "/games_off.txt"

// Sent to whoever connects to STATUS_PORT. The app also finds it in ElysiumNet.elf: raise it on every release.
static const char version[] = "ESTUFF/1.3\n";
static const uint32_t bo2_sdk[2] = {0x13090001, 0x12000038};

static uint64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

__attribute__((format(printf, 1, 2))) static void say(const char *fmt, ...) {
  if (!ELYSIUMNET_DEBUG) return;
  char line[700];
  int n = snprintf(line, sizeof(line), "[%llu ms] ", (unsigned long long)now_ms());
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
  va_end(ap);
  if (m < 0) return;
  n += m;
  if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
  line[n++] = '\n';
  const int fd = open(HOME "/debug.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (fd < 0) return;
  write(fd, line, n);
  fsync(fd);
  close(fd);
}

__attribute__((format(printf, 1, 2))) static void toast(const char *fmt, ...) {
  struct { char head[45]; char message[3075]; } r;
  memset(&r, 0, sizeof(r));
  va_list ap;
  va_start(ap, fmt);
  const int n = snprintf(r.message, sizeof(r.message), "[ElysiumNet] ");
  vsnprintf(r.message + n, sizeof(r.message) - n, fmt, ap);
  va_end(ap);
  sceKernelSendNotificationRequest(0, &r, sizeof(r), 0);
  say("toast: %s", r.message);
}

// ---- finding the game -------------------------------------------------------

typedef struct { pid_t pid; int64_t started; long flag; char stat; char comm[COMMLEN + 1]; } proc_t;

static int is_title(pid_t pid) {
  struct { uint32_t app_id, type; uint64_t unknown; char title[16]; char rest[0x100]; } info;
  memset(&info, 0, sizeof(info));
  return sceKernelGetAppInfo(pid, &info) == 0 && !strncmp(info.title, TITLE, sizeof(TITLE) - 1);
}

// Every process, from the full list: the PS5's single-process query did not answer.
static char *process_list(size_t *len) {
  int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  *len = 0;
  if (sysctl(mib, 4, NULL, len, NULL, 0) || !*len) return NULL;
  *len += 0x8000;
  char *buf = malloc(*len);
  if (buf && sysctl(mib, 4, buf, len, NULL, 0)) { free(buf); buf = NULL; }
  return buf;
}

static const struct kinfo_proc *next_process(const char *buf, size_t len, size_t *at) {
  if (*at + sizeof(struct kinfo_proc) > len) return NULL;
  const struct kinfo_proc *k = (const struct kinfo_proc *)(buf + *at);
  if (k->ki_structsize < (int)sizeof(*k) || (size_t)k->ki_structsize > len - *at) return NULL;
  *at += k->ki_structsize;
  return k;
}

static int ending(const struct kinfo_proc *k) { return k->ki_stat == SZOMB || (k->ki_flag & P_WEXIT); }

static int title_processes(proc_t *out, int max) {
  size_t len, at = 0;
  int n = 0;
  char *buf = process_list(&len);
  const struct kinfo_proc *k;
  if (!buf) return 0;
  while (n < max && (k = next_process(buf, len, &at))) {
    if (k->ki_pid <= 1 || ending(k) || !is_title(k->ki_pid)) continue;
    out[n].pid = k->ki_pid;
    out[n].started = k->ki_start.tv_sec;
    out[n].flag = k->ki_flag;
    out[n].stat = k->ki_stat;
    strlcpy(out[n].comm, k->ki_comm, sizeof(out[n].comm));
    n++;
  }
  free(buf);
  return n;
}

// 1 running, 0 gone, -1 could not tell.
static int process_state(pid_t pid, long *flag, char *stat) {
  size_t len, at = 0;
  int r = 0;
  char *buf = process_list(&len);
  const struct kinfo_proc *k;
  if (!buf) return -1;
  while ((k = next_process(buf, len, &at)))
    if (k->ki_pid == pid) {
      *flag = k->ki_flag;
      *stat = k->ki_stat;
      r = !ending(k);
      break;
    }
  free(buf);
  return r;
}

static int alive(pid_t pid) {
  long f = 0;
  char s = 0;
  const int r = process_state(pid, &f, &s);
  if (r < 1) say("pid %d: state %d flag 0x%lx stat %d", pid, r, f, s);
  return r != 0;
}

// ---- files ------------------------------------------------------------------

static uint8_t *read_file(const char *path, size_t limit, size_t *size) {
  struct stat st;
  const int fd = open(path, O_RDONLY);
  if (fd < 0) return NULL;
  uint8_t *data = NULL;
  size_t done = 0, want = 0;
  if (!fstat(fd, &st) && st.st_size > 0) {
    want = limit && (size_t)st.st_size > limit ? limit : (size_t)st.st_size;
    data = malloc(want);
    while (data && done < want) {
      const ssize_t r = read(fd, data + done, want - done);
      if (r <= 0) break;
      done += r;
    }
  }
  close(fd);
  if (data && done != want) { free(data); data = NULL; }
  *size = done;
  return data;
}

static int turned_off(void) {
  size_t size = 0;
  uint8_t *d = read_file(OFF_LIST, 0x4000, &size);
  const size_t len = sizeof(TITLE) - 1;
  int off = 0;
  for (size_t i = 0; d && !off && i + len <= size; i++)
    off = (!i || d[i - 1] == '\n') && !memcmp(d + i, TITLE, len) && (i + len == size || d[i + len] == '\n' || d[i + len] == '\r');
  free(d);
  return off;
}

// Offset of the ELF header: 0 for a plain ELF, after the segment table for a signed one.
static long elf_header(const uint8_t *d, size_t size) {
  uint32_t magic;
  uint16_t entries;
  size_t at = 0;
  if (size < 0x40) return -1;
  memcpy(&magic, d, 4);
  if (magic == 0x1d3d154f || magic == 0xeef51454) {
    memcpy(&entries, d + 0x18, 2);
    at = 0x20 + (size_t)entries * 0x20;
  }
  if (at + sizeof(Elf64_Ehdr) > size || memcmp(d + at, ELFMAG, SELFMAG)) return -1;
  const Elf64_Ehdr *e = (const Elf64_Ehdr *)(d + at);
  if (e->e_phentsize != sizeof(Elf64_Phdr) || at + e->e_phoff + (size_t)e->e_phnum * sizeof(Elf64_Phdr) > size) return -1;
  return at;
}

static const Elf64_Phdr *find_phdr(const uint8_t *d, long elf, uint32_t type) {
  const Elf64_Ehdr *e = (const Elf64_Ehdr *)(d + elf);
  const Elf64_Phdr *p = (const Elf64_Phdr *)(d + elf + e->e_phoff);
  for (int i = 0; i < e->e_phnum; i++)
    if (p[i].p_type == type) return p + i;
  return NULL;
}

// File position of an ELF offset inside a signed file (uncompressed, unencrypted segments only).
static long file_offset(const uint8_t *d, size_t size, long elf, uint64_t offset, size_t len) {
  if (!elf) return offset + len <= size ? (long)offset : -1;
  const Elf64_Ehdr *e = (const Elf64_Ehdr *)(d + elf);
  const Elf64_Phdr *p = (const Elf64_Phdr *)(d + elf + e->e_phoff);
  uint16_t entries;
  memcpy(&entries, d + 0x18, 2);
  for (int i = 0; i < entries; i++) {
    uint64_t s[4];
    memcpy(s, d + 0x20 + (size_t)i * 0x20, sizeof(s));
    const unsigned seg = (s[0] >> 20) & 0xfff;
    if (!(s[0] & 0x800) || (s[0] & 0xa) || seg >= e->e_phnum) continue;
    if (offset < p[seg].p_offset || offset + len > p[seg].p_offset + s[2]) continue;
    const uint64_t at = s[1] + offset - p[seg].p_offset;
    return at + len <= size ? (long)at : -1;
  }
  return -1;
}

// The SDK pair the running game was built with.
static int game_sdk(pid_t pid, const char *sandbox, const char *exe, uint32_t sdk[2]) {
  char path[PATH_MAX];
  size_t size = 0;
  int ok = 0;
  snprintf(path, sizeof(path), "%s/app0/%s", sandbox, exe);
  uint8_t *d = read_file(path, 0x4000, &size);
  if (!d) { say("game sdk: cannot read %s errno=%d", path, errno); return 0; }
  const long elf = elf_header(d, size);
  const Elf64_Phdr *param = elf >= 0 ? find_phdr(d, elf, 0x61000001) : NULL;
  const uint64_t base = kernel_dynlib_mapbase_addr(pid, 0);
  uint32_t v[6] = {0};
  if (param && base && !kernel_proc_copyout(pid, base + param->p_vaddr, v, sizeof(v)) && v[2] == 0x4942524f && v[5]) {
    sdk[0] = v[4];
    sdk[1] = v[5];
    ok = 1;
  }
  say("game sdk: base=0x%llx ok=%d %08x %08x", (unsigned long long)base, ok, v[4], v[5]);
  free(d);
  return ok;
}

// A copy of the plugin that states the same SDK as the game. The original file is never changed.
static int prepare(const char *from, const char *to, const uint32_t sdk[2]) {
  size_t size = 0;
  int ok = 0;
  uint8_t *d = read_file(from, 0, &size);
  if (!d) { say("plugin: cannot read %s errno=%d", from, errno); return 0; }
  const long elf = elf_header(d, size);
  const Elf64_Phdr *param = elf >= 0 ? find_phdr(d, elf, 0x61000002) : NULL;
  const long at = param && param->p_filesz >= 0x20 ? file_offset(d, size, elf, param->p_offset, 0x20) : -1;
  uint32_t v[8] = {0};
  if (at >= 0) memcpy(v, d + at, sizeof(v));
  if (v[2] != 0x3c13f4bf || v[3] < 3) {
    say("plugin: %s is not a PS5 plugin (elf=%ld param=%ld)", from, elf, at);
  } else {
    say("plugin: %s %zu bytes, sdk %08x %08x -> %08x %08x", from, size, v[4], v[5], sdk[0], sdk[1]);
    memcpy(d + at + 16, sdk, 8);
    mkdir(RUN, 0777);
    chmod(RUN, 0777);
    unlink(to);
    const int fd = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0) {
      ok = write(fd, d, size) == (ssize_t)size && !fsync(fd);
      ok = !close(fd) && ok;
      chmod(to, 0777);
    }
    if (!ok) say("plugin: cannot write %s errno=%d", to, errno);
  }
  free(d);
  return ok;
}

// ---- making the file visible inside the game's sandbox ----------------------

static char mounted[PATH_MAX];

static int find_sandbox(char *out, size_t size) {
  DIR *dir = opendir("/mnt/sandbox");
  struct dirent *e;
  struct stat st;
  int found = 0;
  if (!dir) return 0;
  while (!found && (e = readdir(dir))) {
    char app[PATH_MAX];
    if (strncmp(e->d_name, TITLE "_", sizeof(TITLE))) continue;
    snprintf(out, size, "/mnt/sandbox/%s", e->d_name);
    snprintf(app, sizeof(app), "%s/app0/eboot.bin", out);
    found = !stat(app, &st);
  }
  closedir(dir);
  return found;
}

static int as_system(int (*work)(const char *), const char *arg) {
  const pid_t me = getpid();
  uint8_t caps[16], full[16];
  memset(full, 0xff, sizeof(full));
  const uint64_t authid = kernel_get_ucred_authid(me);
  if (!authid || kernel_get_ucred_caps(me, caps)) return -1;
  kernel_set_ucred_authid(me, 0x4801000000000013);
  kernel_set_ucred_caps(me, full);
  const int rc = work(arg);
  const int saved = errno;
  kernel_set_ucred_authid(me, authid);
  kernel_set_ucred_caps(me, caps);
  errno = saved;
  return rc;
}

static int do_mount(const char *at) {
  const char *kv[] = {"fstype", "nullfs", "from", "/user/data", "fspath", at};
  struct iovec iov[6];
  for (int i = 0; i < 6; i++) iov[i] = (struct iovec){(void *)kv[i], strlen(kv[i]) + 1};
  if (mkdir(at, 0777) && errno != EEXIST) return -1;
  return syscall(SYS_nmount, iov, 6, 0);
}

static int do_unmount(const char *at) {
  return unmount(at, 0) ? unmount(at, MNT_FORCE) : 0;
}

static int show_data(const char *sandbox, const char *file) {
  char at[PATH_MAX], probe[PATH_MAX];
  struct stat st;
  snprintf(at, sizeof(at), "%s/data", sandbox);
  snprintf(probe, sizeof(probe), "%s%s", sandbox, file);
  if (!stat(probe, &st)) { say("files: already visible at %s", probe); return 1; }
  say("files: mounting /user/data at %s", at);
  const int rc = as_system(do_mount, at);
  say("files: mount rc=%d errno=%d", rc, rc ? errno : 0);
  if (!rc) strlcpy(mounted, at, sizeof(mounted));
  const int seen = !stat(probe, &st);
  say("files: visible=%d", seen);
  return seen;
}

static void hide_data(void) {
  if (!mounted[0]) return;
  const int rc = as_system(do_unmount, mounted);
  say("files: unmount %s rc=%d errno=%d", mounted, rc, rc ? errno : 0);
  mounted[0] = 0;
}

// The loader cannot find out the title id from inside a PS5 game. It reads and deletes this.
static int write_title(void) {
  const int fd = open(RUN "/title", O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) return 0;
  const int ok = write(fd, TITLE, sizeof(TITLE) - 1) == (ssize_t)sizeof(TITLE) - 1;
  close(fd);
  chmod(RUN "/title", 0666);
  return ok;
}

// Everything loadable in RUN is a temporary copy.
static void clean_run(void) {
  DIR *dir = opendir(RUN);
  struct dirent *e;
  if (!dir) return;
  while ((e = readdir(dir))) {
    char path[PATH_MAX];
    const size_t n = strlen(e->d_name);
    if (n < 5 || strcmp(e->d_name + n - 4, ".prx")) continue;
    snprintf(path, sizeof(path), RUN "/%s", e->d_name);
    say("files: removing %s rc=%d", path, unlink(path));
  }
  closedir(dir);
}

// ---- running the load inside the game ---------------------------------------

// Main thread: switch to our own stack, pthread_create(load_thread), int3.
static const uint8_t spawn_code[] = {
    0x48, 0x8B, 0x67, 0x30, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0x7C, 0x24, 0x10, 0x48,
    0x8B, 0x47, 0x18, 0x48, 0x89, 0xF9, 0x48, 0x8B, 0x57, 0x28, 0x31, 0xF6, 0x48, 0x8B,
    0x7F, 0x20, 0xFF, 0xD0, 0x48, 0x8B, 0x54, 0x24, 0x10, 0x48, 0x89, 0x42, 0x38, 0xCC};

// New thread: result = sceKernelLoadStartModule(path, 0, 0, 0, 0, 0).
static const uint8_t load_code[] = {
    0x55, 0x48, 0x89, 0xE5, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x89, 0x7C,
    0x24, 0x20, 0x48, 0x8B, 0x07, 0x48, 0x8B, 0x4F, 0x08, 0x48, 0x89, 0xCF, 0x31, 0xF6, 0x31,
    0xD2, 0x31, 0xC9, 0x45, 0x31, 0xC0, 0x45, 0x31, 0xC9, 0xFF, 0xD0, 0x48, 0x8B, 0x54, 0x24,
    0x20, 0x48, 0x89, 0x42, 0x10, 0x48, 0x89, 0xEC, 0x5D, 0xC3};

typedef struct {
  uint64_t load, path;
  int64_t result;
  uint64_t create, thread, entry, stack;
  int64_t created;
  char name[0x100];
} context_t;
_Static_assert(offsetof(context_t, created) == 0x38, "layout used by spawn_code");

#define PENDING INT64_MIN

static int release(pid_t pid) {
  long flag = 0;
  char stat = 0;
  int rc = pt_detach(pid, 0);
  for (int i = 0; i < 20; i++) {
    const int r = process_state(pid, &flag, &stat);
    if (r == 0) { say("release: the game is gone"); return 0; }
    if (r > 0 && !(flag & P_TRACED)) break;
    usleep(20000);
    rc = pt_detach(pid, 0);
  }
  if (!(flag & P_TRACED) && stat == SSTOP) kill(pid, SIGCONT);
  say("release: rc=%d traced=%d stat=%d", rc, (flag & P_TRACED) != 0, stat);
  return !(flag & P_TRACED);
}

static int wait_stop(pid_t pid, int timeout_ms, int *sig) {
  const uint64_t end = now_ms() + timeout_ms;
  for (;;) {
    int status = 0;
    const pid_t got = waitpid(pid, &status, WNOHANG);
    if (got == pid) {
      if (!WIFSTOPPED(status)) return -1;
      *sig = WSTOPSIG(status);
      return 1;
    }
    if (got < 0 && errno != EINTR) return -1;
    if (now_ms() >= end) return 0;
    usleep(1000);
  }
}

// Runs spawn_code on the stopped thread, then puts that thread back exactly as it was.
static int run_spawn(pid_t pid, intptr_t code, intptr_t arg) {
  const int tid = pt_lwpid(pid);
  struct reg saved, run;
  int sig = 0, hit = 0;
  if (tid <= 0 || pt_getregs(tid, &saved)) return 0;
  run = saved;
  run.r_rip = code;
  run.r_rdi = arg;
  if (pt_setregs(tid, &run)) return 0;
  for (int i = 0; i < 64 && !hit; i++) {
    if (pt_continue(pid, sig)) break;
    int r = wait_stop(pid, 5000, &sig);
    if (r == 0) {
      say("spawn: no answer, stopping the game to put it back");
      kill(pid, SIGSTOP);
      r = wait_stop(pid, 5000, &sig);
      if (r == 1) pt_setregs(tid, &saved);
      return 0;
    }
    if (r < 0) { say("spawn: the game ended"); return 0; }
    hit = sig == SIGTRAP && pt_lwpid(pid) == tid;
    if (!hit) say("spawn: other stop, signal %d", sig);
    if (sig == SIGSTOP || sig == SIGTRAP) sig = 0;
  }
  return !pt_setregs(tid, &saved) && hit;
}

static int load(pid_t pid, const char *path, int *handle) {
  context_t c;
  memset(&c, 0, sizeof(c));
  c.load = pt_resolve(pid, "wzvqT4UqKX8");
  c.create = pt_resolve(pid, "OxhIB8LB-PQ");
  say("load: sceKernelLoadStartModule=0x%llx pthread_create=0x%llx", (unsigned long long)c.load, (unsigned long long)c.create);
  if (!c.load || !c.create || strlen(path) >= sizeof(c.name)) return 0;

  say("load: attaching");
  if (pt_attach(pid)) { say("load: attach failed errno=%d", errno); return 0; }
  const intptr_t at = pt_mmap(pid, 0, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int started = 0;
  if (at < 0x10000) {
    say("load: no memory in the game (0x%lx)", (long)at);
  } else {
    const intptr_t code = at + PAGE;
    c.path = at + offsetof(context_t, name);
    c.result = c.created = PENDING;
    c.thread = at + 0x1000;
    c.entry = code + 0x80;
    c.stack = at + REGION - 0x10;
    strcpy(c.name, path);
    if (pt_copyin(pid, &c, at, sizeof(c)) || pt_copyin(pid, spawn_code, code, sizeof(spawn_code)) ||
        pt_copyin(pid, load_code, code + 0x80, sizeof(load_code)))
      say("load: cannot write into the game errno=%d", errno);
    else if (kernel_mprotect(pid, at, REGION, PROT_READ | PROT_WRITE | PROT_EXEC))
      say("load: cannot make the code runnable");
    else {
      say("load: starting the load thread");
      const int ran = run_spawn(pid, code, at);
      pt_copyout(pid, at + offsetof(context_t, created), &c.created, 8);
      started = ran && c.created == 0;
      say("load: ran=%d pthread_create=%lld", ran, (long long)c.created);
    }
  }
  release(pid);
  if (!started) return 0;

  const uint64_t end = now_ms() + LOAD_TIMEOUT_MS;
  while (now_ms() < end) {
    if (!alive(pid)) { say("load: the game closed while loading"); return 0; }
    int64_t r = PENDING;
    if (!kernel_proc_copyout(pid, at + offsetof(context_t, result), &r, 8) && r != PENDING) {
      *handle = (int)r;
      say("load: finished, result 0x%x", *handle);
      return 1;
    }
    usleep(100000);
  }
  say("load: no result after %d ms", LOAD_TIMEOUT_MS);
  return 0;
}

// ---- one game process -------------------------------------------------------

static void handle_game(pid_t pid, const char *exe) {
  char sandbox[PATH_MAX], copy[PATH_MAX];
  uint32_t sdk[2] = {bo2_sdk[0], bo2_sdk[1]};
  const char *plugin = NULL;
  struct stat st;
  int handle = 0;

  say("==== %s pid %d", exe, pid);
  if (turned_off()) { say("turned off in the app"); return; }
  for (size_t i = 0; i < sizeof(plugins) / sizeof(*plugins) && !plugin; i++)
    if (!stat(plugins[i], &st)) plugin = plugins[i];
  if (!plugin) { toast("Files are missing. Open the ElysiumNet app and choose Repair installation."); return; }

  say("using %s", plugin);
  if (!find_sandbox(sandbox, sizeof(sandbox))) { toast("Could not start online play. Close the game and open it again. (code 1)"); return; }
  game_sdk(pid, sandbox, exe, sdk);
  snprintf(copy, sizeof(copy), RUN "/%s", strrchr(plugin, '/') + 1);
  if (!prepare(plugin, copy, sdk) || !write_title()) { toast("Could not start online play. Close the game and open it again. (code 2)"); return; }

  if (!show_data(sandbox, copy)) { toast("Could not start online play. Close the game and open it again. (code 3)"); return; }

  if (!alive(pid)) { say("the game closed"); return; }
  const int done = load(pid, copy, &handle);
  if (done) unlink(copy);
  if (!done) { toast("Could not start online play. Close the game and open it again. (code 4)"); return; }
  if (handle <= 0) { toast("Could not start online play. Close the game and open it again. (code 5, 0x%08x)", handle); return; }
  say("plugin loaded");
}

// ---- status port, this console only ------------------------------------------

static int status_open(void) {
  const int s = socket(AF_INET, SOCK_STREAM, 0), on = 1;
  struct sockaddr_in a;
  if (s < 0) return -1;
  memset(&a, 0, sizeof(a));
  a.sin_len = sizeof(a);
  a.sin_family = AF_INET;
  a.sin_port = htons(STATUS_PORT);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 16) || fcntl(s, F_SETFL, O_NONBLOCK)) {
    say("status port: errno=%d", errno);
    close(s);
    return -1;
  }
  return s;
}

// Answers one caller. Returns 1 when the app asked us to make room for a newer version.
static int status_answer(int *s, int playing) {
  const struct timeval wait = {0, 300000};
  char ask[8] = {0};
  int stop = 0;
  if (*s < 0 && (*s = status_open()) < 0) return 0;
  const int c = accept(*s, NULL, NULL);
  if (c < 0) {
    if (errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED) { close(*s); *s = -1; }
    return 0;
  }
  fcntl(c, F_SETFL, 0);
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
  setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
  if (write(c, version, sizeof(version) - 1) > 0 && read(c, ask, sizeof(ask) - 1) > 0 && !strncmp(ask, "stop", 4)) {
    stop = !playing;
    write(c, stop ? "bye\n" : "busy\n", stop ? 4 : 5);
  }
  close(c);
  return stop;
}

int main(void) {
  struct { pid_t pid; int64_t started; int handled; char exe[64]; } seen[8];
  memset(seen, 0, sizeof(seen));
  mkdir(HOME, 0777);
  const int lock = open(HOME "/estuff.lock", O_RDWR | O_CREAT, 0666);
  if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
    toast("Already running");
    return 0;
  }
  syscall(SYS_thr_set_name, -1, "ElysiumNet");
  signal(SIGPIPE, SIG_IGN);
  say("######## built " __DATE__ " " __TIME__ ", firmware %08x", kernel_get_fw_version());
  toast("Ready. Start Black Ops 2");
  int status = status_open();
  int dirty = 1;

  for (;; usleep(250000)) {
    proc_t p[8];
    const int n = title_processes(p, 8);
    for (int s = 0; s < 8; s++) {
      int here = 0;
      for (int i = 0; i < n; i++) here |= p[i].pid == seen[s].pid && p[i].started == seen[s].started;
      if (seen[s].pid && !here) { say("%s pid %d ended", seen[s].exe, seen[s].pid); seen[s].pid = 0; }
    }
    if (!n) hide_data();
    if (!n && dirty) { clean_run(); dirty = 0; }
    if (status_answer(&status, n > 0)) { say("stopped by the app"); return 0; }
    struct timeval now;
    gettimeofday(&now, NULL);
    for (int i = 0; i < n; i++) {
      char path[PATH_MAX] = {0};
      int s = -1, spare = -1;
      for (int j = 0; j < 8; j++) {
        if (seen[j].pid == p[i].pid) s = j;
        if (!seen[j].pid) spare = j;
      }
      if ((s < 0 && spare < 0) || now.tv_sec - p[i].started < 2) continue;
      if (kernel_dynlib_path(p[i].pid, 0, path, sizeof(path) - 1)) path[0] = 0;
      const char *exe = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
      if (s < 0) {
        s = spare;
        memset(&seen[s], 0, sizeof(seen[s]));
        seen[s].pid = p[i].pid;
        seen[s].started = p[i].started;
      }
      if (strncmp(seen[s].exe, exe, sizeof(seen[s].exe) - 1)) {
        strlcpy(seen[s].exe, exe, sizeof(seen[s].exe));
        seen[s].handled = 0;
        say("game process pid %d name '%s' file '%s'", p[i].pid, p[i].comm, path);
      }
      if (seen[s].handled || (strcmp(exe, "codmp.elf") && strcmp(exe, "codzm.elf"))) continue;
      if (now.tv_sec - p[i].started < SETTLE_SECONDS) continue;
      seen[s].handled = 1;
      dirty = 1;
      handle_game(p[i].pid, seen[s].exe);
      break;
    }
  }
}
