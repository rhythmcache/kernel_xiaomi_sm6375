// SPDX-License-Identifier: GPL-2.0
/*
 * Fast EROFS guest verifier for QEMU debug/KASAN matrix:
 * - EROFS read-only enforcement (open O_WRONLY, unlink)
 * - Symlink target check
 * - Large directory readdir() completeness check
 * - mmap() past-EOF zero-fill check + multi-threaded random pread() vs mmap()
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct test_file {
	char path[512];
	size_t size;
	uint8_t *mapped;
	size_t map_len;
};

static struct test_file *g_files;
static int g_nfiles;
static unsigned int g_seed;

static int check_ro(const char *mnt)
{
	char p[512];
	int fd;

	snprintf(p, sizeof(p), "%s/p1.bin", mnt);
	fd = open(p, O_WRONLY);
	if (fd >= 0 || errno != EROFS) {
		fprintf(stderr, "open(O_WRONLY) expected EROFS, got fd=%d errno=%d\n",
			fd, errno);
		if (fd >= 0)
			close(fd);
		return -1;
	}
	if (unlink(p) == 0 || errno != EROFS) {
		fprintf(stderr, "unlink() expected EROFS, got errno=%d\n", errno);
		return -1;
	}
	return 0;
}

static int check_symlink(const char *mnt)
{
	char p[512], buf[128];
	ssize_t n;

	snprintf(p, sizeof(p), "%s/link_p1", mnt);
	n = readlink(p, buf, sizeof(buf) - 1);
	if (n < 0) {
		perror("readlink");
		return -1;
	}
	buf[n] = '\0';
	if (strcmp(buf, "p1.bin") != 0) {
		fprintf(stderr, "readlink mismatch: got '%s'\n", buf);
		return -1;
	}
	return 0;
}

static int check_readdir(const char *mnt, int expected)
{
	char p[512];
	DIR *d;
	struct dirent *de;
	uint8_t *seen;
	int count = 0;

	snprintf(p, sizeof(p), "%s/many_files", mnt);
	d = opendir(p);
	if (!d) {
		perror("opendir many_files");
		return -1;
	}
	seen = calloc(expected + 1, 1);
	if (!seen) {
		closedir(d);
		return -1;
	}
	while ((de = readdir(d)) != NULL) {
		int idx;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (sscanf(de->d_name, "f_%d.txt", &idx) != 1 ||
		    idx < 1 || idx > expected) {
			fprintf(stderr, "unexpected dirent: %s\n", de->d_name);
			free(seen);
			closedir(d);
			return -1;
		}
		if (seen[idx]) {
			fprintf(stderr, "duplicate dirent: %s\n", de->d_name);
			free(seen);
			closedir(d);
			return -1;
		}
		seen[idx] = 1;
		count++;
	}
	closedir(d);
	free(seen);
	if (count != expected) {
		fprintf(stderr, "readdir count %d != %d\n", count, expected);
		return -1;
	}
	return 0;
}

static void *pread_worker(void *arg)
{
	unsigned int rng = g_seed ^ (unsigned int)(uintptr_t)arg;
	uint8_t buf[4096];
	int iter;

	for (iter = 0; iter < 256; iter++) {
		int fi = rand_r(&rng) % g_nfiles;
		struct test_file *tf = &g_files[fi];
		int fd;
		size_t off, len;
		ssize_t n;

		if (tf->size == 0)
			continue;
		off = rand_r(&rng) % tf->size;
		len = 1 + (rand_r(&rng) % sizeof(buf));
		if (off + len > tf->size)
			len = tf->size - off;

		fd = open(tf->path, O_RDONLY);
		if (fd < 0) {
			perror(tf->path);
			return (void *)(uintptr_t)1;
		}
		n = pread(fd, buf, len, (off_t)off);
		close(fd);
		if (n != (ssize_t)len) {
			fprintf(stderr, "short pread on %s @ %zu: %zd != %zu (errno=%d)\n",
				tf->path, off, n, len, errno);
			return (void *)(uintptr_t)2;
		}
		if (memcmp(buf, tf->mapped + off, len) != 0) {
			fprintf(stderr, "pread/mmap mismatch on %s @ %zu\n",
				tf->path, off);
			return (void *)(uintptr_t)3;
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	static const char *const names[] = {
		"empty.bin", "p1.bin", "p4095.bin", "p4096.bin", "p4097.bin",
		"c65535.bin", "c65536.bin", "c65537.bin", "zeros.bin",
		"unaligned.bin", "dedupe_a.bin", "dedupe_b.bin", "big.bin"
	};
	const char *mnt;
	int threads, i;
	long pgsz = sysconf(_SC_PAGESIZE);
	pthread_t *tids;

	if (argc < 4) {
		fprintf(stderr, "Usage: %s <mnt> <threads> <seed>\n", argv[0]);
		return 2;
	}
	mnt = argv[1];
	threads = atoi(argv[2]);
	if (threads < 1 || threads > 64) {
		fprintf(stderr, "invalid thread count: %d\n", threads);
		return 2;
	}
	g_seed = (unsigned int)strtoul(argv[3], NULL, 0);

	if (check_ro(mnt) || check_symlink(mnt) || check_readdir(mnt, 2000))
		return 1;

	g_nfiles = (int)(sizeof(names) / sizeof(names[0]));
	g_files = calloc(g_nfiles, sizeof(*g_files));
	if (!g_files)
		return 1;

	for (i = 0; i < g_nfiles; i++) {
		struct stat st;
		int fd;
		size_t tail;

		snprintf(g_files[i].path, sizeof(g_files[i].path), "%s/%s",
			 mnt, names[i]);
		fd = open(g_files[i].path, O_RDONLY);
		if (fd < 0 || fstat(fd, &st) < 0) {
			perror(g_files[i].path);
			return 1;
		}
		g_files[i].size = (size_t)st.st_size;
		if (st.st_size > 0) {
			g_files[i].map_len = ((size_t)st.st_size + pgsz - 1) &
					     ~((size_t)pgsz - 1);
			g_files[i].mapped = mmap(NULL, g_files[i].map_len,
						 PROT_READ, MAP_PRIVATE, fd, 0);
			if (g_files[i].mapped == MAP_FAILED) {
				perror("mmap");
				close(fd);
				return 1;
			}
			for (tail = g_files[i].size; tail < g_files[i].map_len;
			     tail++) {
				if (g_files[i].mapped[tail] != 0) {
					fprintf(stderr,
						"non-zero past EOF on %s @ %zu\n",
						g_files[i].path, tail);
					close(fd);
					return 1;
				}
			}
		}
		close(fd);
	}

	tids = calloc(threads, sizeof(*tids));
	if (!tids)
		return 1;
	for (i = 0; i < threads; i++) {
		if (pthread_create(&tids[i], NULL, pread_worker,
				   (void *)(uintptr_t)(i + 1)) != 0) {
			fprintf(stderr, "pthread_create(%d) failed\n", i);
			return 1;
		}
	}
	for (i = 0; i < threads; i++) {
		void *ret = NULL;

		pthread_join(tids[i], &ret);
		if (ret)
			return 1;
	}

	for (i = 0; i < g_nfiles; i++) {
		if (g_files[i].mapped)
			munmap(g_files[i].mapped, g_files[i].map_len);
	}
	free(tids);
	free(g_files);
	return 0;
}
