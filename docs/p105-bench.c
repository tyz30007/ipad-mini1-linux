#define _GNU_SOURCE
#include <arm_neon.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---- 1. Integer workload (CRC/hash mix + sieve) ---- */
static uint64_t int_work(uint64_t iters)
{
	uint32_t a = 0x12345678u, b = 0x9abcdef0u, c = 0xfedcba98u, d = 0x87654321u;
	for (uint64_t i = 0; i < iters; i++) {
		a = (a ^ (b << 5) ^ (c >> 3)) + 0x9e3779b9u;
		b = (b ^ (c << 7) ^ (d >> 11)) + a;
		c = (c ^ (d << 13) ^ (a >> 7)) + b;
		d = (d ^ (a << 3) ^ (b >> 5)) + c;
	}
	return (uint64_t)a + b + c + d;
}

/* ---- 2. FP32 scalar vs NEON FMA ---- */
static float fp_scalar_work(uint64_t iters)
{
	float a0 = 1.0001f, a1 = 1.0002f, a2 = 1.0003f, a3 = 1.0004f;
	float m = 0.9999991f, k = 0.0000013f;
	for (uint64_t i = 0; i < iters; i++) {
		a0 = a0 * m + k;
		a1 = a1 * m + k;
		a2 = a2 * m + k;
		a3 = a3 * m + k;
	}
	return a0 + a1 + a2 + a3;
}

static float fp_neon_work(uint64_t iters)
{
	float32x4_t v0 = {1.0001f, 1.0002f, 1.0003f, 1.0004f};
	float32x4_t v1 = {1.0005f, 1.0006f, 1.0007f, 1.0008f};
	float32x4_t m = vdupq_n_f32(0.9999991f);
	float32x4_t k = vdupq_n_f32(0.0000013f);
	for (uint64_t i = 0; i < iters; i++) {
		v0 = vmlaq_f32(k, v0, m);
		v1 = vmlaq_f32(k, v1, m);
	}
	v0 = vaddq_f32(v0, v1);
	return vgetq_lane_f32(v0, 0) + vgetq_lane_f32(v0, 1) +
	       vgetq_lane_f32(v0, 2) + vgetq_lane_f32(v0, 3);
}

struct thr_arg {
	int mode;
	uint64_t iters;
	volatile double sink;
};

static void *thr_fn(void *p)
{
	struct thr_arg *a = p;
	if (a->mode == 0)
		a->sink = (double)int_work(a->iters);
	else if (a->mode == 1)
		a->sink = (double)fp_scalar_work(a->iters);
	else
		a->sink = (double)fp_neon_work(a->iters);
	return NULL;
}

static void bench_cpu(int nthreads)
{
	const uint64_t int_iters = 50000000ULL;
	const uint64_t fp_iters  = 40000000ULL;
	const uint64_t ne_iters  = 40000000ULL;
	pthread_t th[4];
	struct thr_arg arg[4];
	double t0, dt;

	/* Integer */
	t0 = now_s();
	for (int i = 0; i < nthreads; i++) {
		arg[i].mode = 0; arg[i].iters = int_iters;
		pthread_create(&th[i], NULL, thr_fn, &arg[i]);
	}
	for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
	dt = now_s() - t0;
	printf("CPU_INT_%dT:   %.1f Mops/s (%.3f s)\n", nthreads,
	       (double)int_iters * 12.0 * nthreads / dt / 1e6, dt);

	/* FP32 scalar (4 FMAs = 8 FLOPs / iter) */
	t0 = now_s();
	for (int i = 0; i < nthreads; i++) {
		arg[i].mode = 1; arg[i].iters = fp_iters;
		pthread_create(&th[i], NULL, thr_fn, &arg[i]);
	}
	for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
	dt = now_s() - t0;
	printf("CPU_FP32_%dT:  %.1f MFLOP/s (%.3f s)\n", nthreads,
	       (double)fp_iters * 8.0 * nthreads / dt / 1e6, dt);

	/* NEON FP32 (8 FMAs = 16 FLOPs / iter) */
	t0 = now_s();
	for (int i = 0; i < nthreads; i++) {
		arg[i].mode = 2; arg[i].iters = ne_iters;
		pthread_create(&th[i], NULL, thr_fn, &arg[i]);
	}
	for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
	dt = now_s() - t0;
	printf("CPU_NEON_%dT:  %.1f MFLOP/s (%.3f s)\n", nthreads,
	       (double)ne_iters * 16.0 * nthreads / dt / 1e6, dt);
}

/* ---- 3. Syscall & pipe context-switch latency ---- */
static void bench_os_latency(void)
{
	const int N = 500000;
	double t0 = now_s();
	for (int i = 0; i < N; i++)
		syscall(SYS_getpid);
	double dt = now_s() - t0;
	printf("SYSCALL_GETPID: %.1f ns/call (%d calls in %.3f s)\n", dt * 1e9 / N, N, dt);

	int p1[2], p2[2];
	if (pipe(p1) == 0 && pipe(p2) == 0) {
		const int M = 20000;
		pid_t pid = fork();
		if (pid == 0) {
			char c;
			for (int i = 0; i < M; i++) {
				if (read(p1[0], &c, 1) != 1) break;
				if (write(p2[1], &c, 1) != 1) break;
			}
			_exit(0);
		} else if (pid > 0) {
			char c = 'x';
			double ts = now_s();
			for (int i = 0; i < M; i++) {
				if (write(p1[1], &c, 1) != 1) break;
				if (read(p2[0], &c, 1) != 1) break;
			}
			double d = now_s() - ts;
			int st;
			waitpid(pid, &st, 0);
			/* M round trips = 2*M context switches */
			printf("CTX_SWITCH_PIPE: %.2f us/switch (%.2f us RTT, %d trips)\n",
			       d * 1e6 / (2.0 * M), d * 1e6 / M, M);
		}
		close(p1[0]); close(p1[1]); close(p2[0]); close(p2[1]);
	}
}

/* ---- 4. Memory bandwidth (read / write / memcpy) across L1, L2, DRAM ---- */
static void bench_mem_bw(const char *label, size_t bytes, size_t total_bytes)
{
	uint32_t *a = NULL, *b = NULL;
	if (posix_memalign((void **)&a, 64, bytes) || posix_memalign((void **)&b, 64, bytes))
		return;
	memset(a, 0x5a, bytes);
	memset(b, 0xa5, bytes);
	size_t reps = total_bytes / bytes;
	if (reps < 3) reps = 3;
	size_t n = bytes / sizeof(uint32_t);
	volatile uint64_t sink = 0;

	/* Read (NEON 64-byte unrolled) */
	double t0 = now_s();
	uint32x4_t acc = vdupq_n_u32(0);
	for (size_t r = 0; r < reps; r++) {
		const uint32_t *p = a;
		const uint32_t *end = a + (n & ~15u);
		while (p < end) {
			uint32x4_t x0 = vld1q_u32(p);
			uint32x4_t x1 = vld1q_u32(p + 4);
			uint32x4_t x2 = vld1q_u32(p + 8);
			uint32x4_t x3 = vld1q_u32(p + 12);
			acc = veorq_u32(acc, veorq_u32(veorq_u32(x0, x1), veorq_u32(x2, x3)));
			p += 16;
		}
	}
	double dt_r = now_s() - t0;
	sink += vgetq_lane_u32(acc, 0);

	/* Write (memset) */
	t0 = now_s();
	for (size_t r = 0; r < reps; r++)
		memset(b, (int)(r & 0xff), bytes);
	double dt_w = now_s() - t0;
	sink += b[0];

	/* Copy (memcpy) - counts read+write (2*bytes) and payload (bytes) */
	t0 = now_s();
	for (size_t r = 0; r < reps; r++)
		memcpy(b, a, bytes);
	double dt_c = now_s() - t0;
	sink += b[n - 1];

	double mb = (double)bytes * (double)reps / (1024.0 * 1024.0);
	printf("MEM_BW %-8s (%6zu KiB): read=%7.1f MiB/s  write=%7.1f MiB/s  memcpy=%7.1f MiB/s (2x=%7.1f MiB/s)\n",
	       label, bytes / 1024, mb / dt_r, mb / dt_w, mb / dt_c, 2.0 * mb / dt_c);
	(void)sink;
	free(a);
	free(b);
}

/* ---- 5. Pointer-chasing latency across L1, L2, DRAM ---- */
static void bench_mem_lat(const char *label, size_t bytes, size_t steps)
{
	size_t stride = 64; /* cache line */
	size_t n = bytes / stride;
	uint32_t *idx = malloc(n * sizeof(uint32_t));
	uint32_t *buf = NULL;
	if (!idx || posix_memalign((void **)&buf, 64, bytes))
		return;
	for (size_t i = 0; i < n; i++) idx[i] = (uint32_t)i;
	/* Fisher-Yates shuffle with deterministic seed */
	uint32_t rng = 0x13579bdfu;
	for (size_t i = n - 1; i > 0; i--) {
		rng = rng * 1664525u + 1013904223u;
		size_t j = rng % (i + 1);
		uint32_t t = idx[i]; idx[i] = idx[j]; idx[j] = t;
	}
	for (size_t i = 0; i < n; i++) {
		size_t cur = idx[i];
		size_t nxt = idx[(i + 1) % n];
		buf[cur * (stride / 4)] = (uint32_t)(nxt * (stride / 4));
	}
	free(idx);

	uint32_t cur = 0;
	/* Warmup */
	for (size_t i = 0; i < n * 2; i++) cur = buf[cur];
	double t0 = now_s();
	for (size_t i = 0; i < steps; i++) {
		cur = buf[cur]; cur = buf[cur]; cur = buf[cur]; cur = buf[cur];
	}
	double dt = now_s() - t0;
	volatile uint32_t sink = cur;
	(void)sink;
	printf("MEM_LAT %-8s (%6zu KiB): %6.2f ns/load\n",
	       label, bytes / 1024, dt * 1e9 / (double)(steps * 4));
	free(buf);
}

int main(void)
{
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	printf("=== p105-bench (online CPUs: %ld) ===\n", ncpu);
	bench_cpu(1);
	if (ncpu >= 2)
		bench_cpu(2);
	bench_os_latency();
	bench_mem_bw("L1",   16 * 1024,        512ULL * 1024 * 1024);
	bench_mem_bw("L2",   256 * 1024,       512ULL * 1024 * 1024);
	bench_mem_bw("DRAM", 16 * 1024 * 1024, 256ULL * 1024 * 1024);
	bench_mem_lat("L1",   16 * 1024,        2000000);
	bench_mem_lat("L2",   256 * 1024,       2000000);
	bench_mem_lat("DRAM", 16 * 1024 * 1024, 500000);
	return 0;
}
