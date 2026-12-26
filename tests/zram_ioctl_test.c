#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/types.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif

struct wb_old { __u64 pidfd, written_bytes; };
struct wb_range { __u64 pidfd, start_addr, size, next_addr, written_bytes; };
struct prefetch { __u64 pidfd; __u32 flags, size; __u64 read_bytes; };
struct prefetch_big { struct prefetch p; __u64 extra; };

#define IOC_WB_OLD       _IOWR(0xBB, 1, struct wb_old)
#define IOC_WB_RANGE     _IOWR(0xBB, 2, struct wb_range)
#define IOC_PREFETCH     _IOWR(0xBB, 3, struct prefetch)
#define IOC_PREFETCH_V0  _IOW(0xBB, 3, __u64)
#define IOC_PREFETCH_BIG _IOWR(0xBB, 3, struct prefetch_big)
#define IOC_VERSION      _IO(0xBB, 4)

#define CHECK(c, ...) do { if (!(c)) { \
	fprintf(stderr, "FAIL line %d (errno %d): ", __LINE__, errno); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)

static size_t psz, npages;
static uint8_t *mem;
static uint32_t *gen;
static int zfd, self;
static const char *zname;
static atomic_int stop;

/* page kinds: 0 compressible, 1 incompressible, 2 same-filled, 3 mixed */
static void make_page(uint8_t *p, size_t i, uint32_t g)
{
	uint64_t x = (i + 1) * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)g << 32);
	uint64_t *w = (uint64_t *)p;
	size_t k, n = psz / 8;

	for (k = 0; k < n; k++) {
		if ((i % 4) == 1 || ((i % 4) == 3 && k < n / 2)) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			w[k] = x;
		} else if ((i % 4) == 2) {
			w[k] = (i + 1) ^ ((uint64_t)g << 32);
		} else {
			w[k] = ((uint64_t)i << 32) ^ g ^ (k % 8);
		}
	}
}

static void verify(size_t i, const char *stage)
{
	uint8_t want[65536];

	make_page(want, i, gen[i]);
	CHECK(!memcmp(mem + i * psz, want, psz),
	      "corrupt page %zu (kind %zu) during %s", i, i % 4, stage);
}

static void pageout(size_t first, size_t count)
{
	CHECK(!madvise(mem + first * psz, count * psz, MADV_PAGEOUT),
	      "MADV_PAGEOUT");
}

static size_t swapped(void)
{
	int fd = open("/proc/self/pagemap", O_RDONLY);
	size_t i, n = 0;
	uint64_t e;

	CHECK(fd >= 0, "open pagemap");
	for (i = 0; i < npages; i++) {
		off_t off = ((uintptr_t)(mem + i * psz) / psz) * 8;
		CHECK(pread(fd, &e, 8, off) == 8, "read pagemap");
		n += (e >> 62) & 1;
	}
	close(fd);
	return n;
}

static void bd_stat(unsigned long long *reads, unsigned long long *writes)
{
	char path[128];
	unsigned long long count;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/block/%s/bd_stat", zname);
	f = fopen(path, "r");
	CHECK(f, "open %s", path);
	CHECK(fscanf(f, "%llu %llu %llu", &count, reads, writes) == 3, "bd_stat");
	fclose(f);
}

/* 1 MiB steps, like mmd */
static uint64_t writeback(void)
{
	uintptr_t addr = (uintptr_t)mem, end = addr + npages * psz;
	uint64_t total = 0;

	while (addr && addr < end) {
		struct wb_range r = { .pidfd = self, .start_addr = addr,
				      .size = 1 << 20 };
		if (ioctl(zfd, IOC_WB_RANGE, &r)) {
			CHECK(errno == EAGAIN, "range writeback");
			usleep(1000);
			continue;
		}
		CHECK(!r.next_addr || r.next_addr > addr, "next_addr stuck");
		total += r.written_bytes;
		addr = r.next_addr;
	}
	return total;
}

static uint64_t do_prefetch(void)
{
	struct prefetch p = { .pidfd = self };

	while (ioctl(zfd, IOC_PREFETCH, &p)) {
		CHECK(errno == EAGAIN, "prefetch");
		usleep(1000);
	}
	CHECK(p.size == sizeof(p), "prefetch size=%u", p.size);
	return p.read_bytes;
}

static void expect_err(unsigned long cmd, void *arg, int err, const char *what)
{
	int ret;

	for (;;) {
		errno = 0;
		ret = ioctl(zfd, cmd, arg);
		if (ret == -1 && errno == EAGAIN && err != EAGAIN) {
			usleep(1000);
			continue;
		}
		break;
	}
	CHECK(ret == -1 && errno == err,
	      "%s: expected errno %d", what, err);
}

static void abi_tests(void)
{
	struct wb_range r = { .pidfd = self, .start_addr = 1 };
	struct prefetch p = { .pidfd = self, .flags = 1 };
	struct prefetch_big b = { .p = { .pidfd = self }, .extra = 1 };
	__u64 v0 = self;
	int st;
	pid_t c;

	CHECK(ioctl(zfd, IOC_VERSION) == 1, "version");
	expect_err(IOC_WB_RANGE, &r, EINVAL, "unaligned start");
	expect_err(IOC_PREFETCH, &p, EINVAL, "nonzero flags");
	expect_err(IOC_PREFETCH_BIG, &b, E2BIG, "unknown field");
	while (ioctl(zfd, IOC_PREFETCH_V0, &v0)) {
		CHECK(errno == EAGAIN, "legacy _IOW prefetch");
		usleep(1000);
	}

	c = fork();
	CHECK(c >= 0, "fork");
	if (!c)
		_exit(0);
	struct prefetch dead = { .pidfd = syscall(__NR_pidfd_open, c, 0) };
	CHECK((int)dead.pidfd >= 0, "pidfd_open child");
	usleep(100000);
	expect_err(IOC_PREFETCH, &dead, ESRCH, "exited process");
	close(dead.pidfd);
	waitpid(c, NULL, 0);

	/* unprivileged legacy call must not leak stack in written_bytes */
	c = fork();
	CHECK(c >= 0, "fork");
	if (!c) {
		struct wb_old o = { .pidfd = self,
				    .written_bytes = 0xAAAAAAAAAAAAAAAAULL };
		CHECK(!setgid(65534) && !setuid(65534), "drop privileges");
		expect_err(IOC_WB_OLD, &o, EPERM, "no CAP_SYS_NICE");
		CHECK(o.written_bytes == 0, "leaked %llx",
		      (unsigned long long)o.written_bytes);
		_exit(0);
	}
	CHECK(waitpid(c, &st, 0) == c && WIFEXITED(st) && !WEXITSTATUS(st),
	      "unprivileged child");
	puts("ok   abi");
}

static void data_tests(void)
{
	unsigned long long r0, w0, r1, w1;
	uint64_t n;
	size_t i, s;

	pageout(0, npages);
	s = swapped();
	CHECK(s > npages / 2, "only %zu/%zu swapped; is zram swap on?", s, npages);

	bd_stat(&r0, &w0);
	n = writeback();
	bd_stat(&r1, &w1);
	CHECK(n && w1 - w0 > npages / 2, "writeback too small: %llu", w1 - w0);

	for (i = 0; i < npages / 2; i++)
		verify(i, "read from backing dev");
	puts("ok   writeback + readback");

	pageout(0, npages);
	writeback();
	bd_stat(&r0, &w0);
	n = do_prefetch();
	bd_stat(&r1, &w1);
	CHECK(n && r1 > r0, "nothing prefetched");

	bd_stat(&r0, &w0);
	writeback();
	bd_stat(&r1, &w1);
	CHECK(w1 - w0 < npages / 4, "blocks not reused: %llu writes", w1 - w0);
	puts("ok   prefetch + block reuse");

	do_prefetch();
	for (i = 0; i < npages; i++)
		verify(i, "read after prefetch");
	puts("ok   prefetch data");
}

/* faults on the first half while ioctls run */
static void *reader(void *arg)
{
	unsigned int seed = (uintptr_t)arg;

	while (!stop)
		verify(rand_r(&seed) % (npages / 2), "concurrent fault");
	return NULL;
}

/* frees and rewrites the second half to hit slot free / cache drop */
static void *churner(void *arg)
{
	unsigned int seed = 7;

	(void)arg;
	while (!stop) {
		size_t i = npages / 2 + rand_r(&seed) % (npages / 2);

		verify(i, "churn");
		CHECK(!madvise(mem + i * psz, psz, MADV_DONTNEED), "DONTNEED");
		gen[i]++;
		make_page(mem + i * psz, i, gen[i]);
		pageout(i, 1);
	}
	return NULL;
}

static void race_test(int seconds)
{
	pthread_t t[5];
	time_t end = time(NULL) + seconds;
	unsigned long loops = 0;
	size_t i;

	for (i = 0; i < 4; i++)
		CHECK(!pthread_create(&t[i], NULL, reader, (void *)(i + 1)), "thread");
	CHECK(!pthread_create(&t[4], NULL, churner, NULL), "thread");

	while (time(NULL) < end) {
		pageout(0, npages);
		writeback();
		do_prefetch();
		pageout(0, npages / 2);
		writeback();
		loops++;
	}
	stop = 1;
	for (i = 0; i < 5; i++)
		pthread_join(t[i], NULL);
	for (i = 0; i < npages; i++)
		verify(i, "final");
	printf("ok   race (%lu loops)\n", loops);
}

int main(int argc, char **argv)
{
	size_t mib = argc > 2 ? strtoul(argv[2], NULL, 0) : 64, i;
	int secs = argc > 3 ? atoi(argv[3]) : 60;

	CHECK(argc > 1, "usage: %s /dev/block/zram0 [MiB] [seconds]", argv[0]);
	setvbuf(stdout, NULL, _IONBF, 0);
	zname = strrchr(argv[1], '/') ? strrchr(argv[1], '/') + 1 : argv[1];
	psz = sysconf(_SC_PAGESIZE);
	npages = (mib << 20) / psz;
	CHECK(npages >= 256, "use at least 1 MiB");

	zfd = open(argv[1], O_RDWR);
	CHECK(zfd >= 0, "open %s", argv[1]);
	self = syscall(__NR_pidfd_open, getpid(), 0);
	CHECK(self >= 0, "pidfd_open");

	mem = mmap(NULL, npages * psz, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(mem != MAP_FAILED, "mmap");
	madvise(mem, npages * psz, MADV_NOHUGEPAGE);
	gen = calloc(npages, sizeof(*gen));
	CHECK(gen, "calloc");
	for (i = 0; i < npages; i++)
		make_page(mem + i * psz, i, 0);

	abi_tests();
	data_tests();
	race_test(secs);
	puts("PASS");
	return 0;
}
