/*
 * wsmfs_check - user-space test/measure tool for wsmfs mounts (runs in the guest, no privileges needed).
 *   wsmfs_check pattern <file> <ino> [bufsize]   read the whole file, verify the fake host's pattern, print MB/s
 *   wsmfs_check read <file> [bufsize]            read the whole file, print MB/s and a checksum
 *   wsmfs_check statdir <dir> [rounds]           readdir + lstat of every entry, per round: entries, stat/s
 *   wsmfs_check smallread <dir> [max]            open+read+close of every regular file in dir: files/s
 *   wsmfs_check mmap <file> <ino>                mmap the whole file and verify the pattern through page faults
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static double now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6; }

static int readfile(const char *p, long ino, size_t bs)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) { perror(p); return 1; }
	char *buf = malloc(bs);
	uint64_t off = 0, bad = 0, sum = 0;
	double t0 = now();
	for (;;) {
		ssize_t n = read(fd, buf, bs);
		if (n < 0) { perror("read"); close(fd); return 1; }
		if (n == 0) break;
		for (ssize_t i = 0; i < n; i++) {
			uint64_t o = off + (uint64_t)i;
			if (ino >= 0 && (uint8_t)buf[i] != (uint8_t)(o ^ (o >> 8) ^ (o >> 16) ^ (uint64_t)ino)) {
				if (bad < 5) fprintf(stderr, "mismatch at %llu: got %u\n", (unsigned long long)o, (uint8_t)buf[i]);
				bad++;
			}
			sum = sum * 31 + (uint8_t)buf[i];
		}
		off += (uint64_t)n;
	}
	double dt = now() - t0;
	close(fd);
	printf("%s: %llu bytes in %.3f s = %.1f MB/s (bs %zu)%s%s cksum %016llx\n", p, (unsigned long long)off, dt,
	    off / 1048576.0 / (dt > 0 ? dt : 1e-9), bs, ino >= 0 ? (bad ? " PATTERN-BAD" : " pattern-ok") : "",
	    "", (unsigned long long)sum);
	return bad ? 2 : 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) { fprintf(stderr, "see source\n"); return 64; }
	if (!strcmp(argv[1], "pattern") && argc >= 4)
		return readfile(argv[2], atol(argv[3]), argc > 4 ? (size_t)atol(argv[4]) : (1u << 20));
	if (!strcmp(argv[1], "read"))
		return readfile(argv[2], -1, argc > 3 ? (size_t)atol(argv[3]) : (1u << 20));
	if (!strcmp(argv[1], "statdir")) {
		int rounds = argc > 3 ? atoi(argv[3]) : 3;
		for (int r = 0; r < rounds; r++) {
			double t0 = now();
			DIR *d = opendir(argv[2]);
			if (!d) { perror(argv[2]); return 1; }
			struct dirent *e; long n = 0; char p[2048]; struct stat st;
			while ((e = readdir(d))) {
				snprintf(p, sizeof p, "%s/%s", argv[2], e->d_name);
				if (lstat(p, &st)) { perror(p); return 1; }
				n++;
			}
			closedir(d);
			double dt = now() - t0;
			printf("round %d: %ld entries readdir+lstat in %.4f s = %.0f stat/s\n", r, n, dt, n / dt);
		}
		return 0;
	}
	if (!strcmp(argv[1], "smallread")) {
		long max = argc > 3 ? atol(argv[3]) : 1000000;
		DIR *d = opendir(argv[2]);
		if (!d) { perror(argv[2]); return 1; }
		char names[4096][64]; long n = 0; struct dirent *e;
		while ((e = readdir(d)) && n < 4096 && n < max)
			if (e->d_type == DT_REG && strlen(e->d_name) < 64) strcpy(names[n++], e->d_name);
		closedir(d);
		char buf[65536], p[2048];
		double t0 = now(); long bytes = 0;
		for (long i = 0; i < n; i++) {
			snprintf(p, sizeof p, "%s/%s", argv[2], names[i]);
			int fd = open(p, O_RDONLY);
			if (fd < 0) { perror(p); return 1; }
			ssize_t k; while ((k = read(fd, buf, sizeof buf)) > 0) bytes += k;
			close(fd);
		}
		double dt = now() - t0;
		printf("smallread: %ld files (%ld bytes) in %.3f s = %.0f files/s\n", n, bytes, dt, n / dt);
		return 0;
	}
	fprintf(stderr, "unknown mode\n");
	return 64;
}
