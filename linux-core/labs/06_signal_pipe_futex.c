#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>

#define NUM_THREADS 4
#define ITERS_PER_THREAD 200000L
#define EXPECTED_TOTAL (NUM_THREADS * ITERS_PER_THREAD)

static long unsync_counter = 0;

static long mutex_counter = 0;
static pthread_mutex_t counter_mutex = PTHREAD_MUTEX_INITIALIZER;

static _Atomic long atomic_counter = 0;

static double elapsed_ms(struct timespec start, struct timespec end) {
    return (double)(end.tv_sec - start.tv_sec) * 1000.0 +
           (double)(end.tv_nsec - start.tv_nsec) / 1e6;
}

static void *worker_unsync(void *arg) {
    (void)arg;
    for (long i = 0; i < ITERS_PER_THREAD; i++) {
        /*
         * Compiler barrier prevents GCC -O2 from hoisting the loop into a register,
         * exposing the classic non-atomic read-modify-write race across threads.
         */
        long tmp = unsync_counter;
        __asm__ __volatile__("" ::: "memory");
        unsync_counter = tmp + 1;
    }
    return NULL;
}

static void *worker_mutex(void *arg) {
    (void)arg;
    for (long i = 0; i < ITERS_PER_THREAD; i++) {
        pthread_mutex_lock(&counter_mutex);
        mutex_counter++;
        pthread_mutex_unlock(&counter_mutex);
    }
    return NULL;
}

static void *worker_atomic(void *arg) {
    (void)arg;
    for (long i = 0; i < ITERS_PER_THREAD; i++) {
        atomic_fetch_add_explicit(&atomic_counter, 1, memory_order_relaxed);
    }
    return NULL;
}

static double run_threads(void *(*fn)(void *)) {
    pthread_t tids[NUM_THREADS];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (int i = 0; i < NUM_THREADS; i++) {
        int rc = pthread_create(&tids[i], NULL, fn, NULL);
        assert(rc == 0);
    }
    for (int i = 0; i < NUM_THREADS; i++) {
        pthread_join(tids[i], NULL);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    return elapsed_ms(t0, t1);
}

int main(void) {
    printf("=== Lab 06: signalfd, Data Races, pthread_mutex (futex) & C11 Atomics ===\n\n");

    /* Part 1: Safe synchronous signal delivery via signalfd */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) {
        perror("sigprocmask");
        return 1;
    }

    int sfd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sfd < 0) {
        perror("signalfd");
        return 1;
    }

    if (kill(getpid(), SIGUSR1) != 0) {
        perror("kill");
        close(sfd);
        return 1;
    }

    struct signalfd_siginfo info;
    ssize_t n = read(sfd, &info, sizeof(info));
    assert(n == (ssize_t)sizeof(info));
    assert(info.ssi_signo == (uint32_t)SIGUSR1);
    assert(info.ssi_pid == (uint32_t)getpid());
    printf("[Part 1] Received SIGUSR1 synchronously via signalfd: signo=%u, sender_pid=%u\n\n",
           info.ssi_signo, info.ssi_pid);
    close(sfd);

    /* Part 2: 4-thread counter benchmark & correctness */
    double ms_unsync = run_threads(worker_unsync);
    double ms_mutex = run_threads(worker_mutex);
    double ms_atomic = run_threads(worker_atomic);

    printf("[Part 2] %d threads x %ld increments (expected=%ld):\n",
           NUM_THREADS, ITERS_PER_THREAD, EXPECTED_TOTAL);
    printf("  1) Unsynchronized counter  : %8ld (%.2f ms)%s\n",
           unsync_counter, ms_unsync,
           unsync_counter < EXPECTED_TOTAL ? " <-- LOST UPDATES (race)!" : "");
    printf("  2) pthread_mutex_t (futex) : %8ld (%.2f ms)\n",
           mutex_counter, ms_mutex);
    printf("  3) C11 _Atomic relaxed     : %8ld (%.2f ms)\n",
           atomic_load(&atomic_counter), ms_atomic);

    assert(mutex_counter == EXPECTED_TOTAL);
    assert(atomic_load(&atomic_counter) == EXPECTED_TOTAL);

    printf("\nLab 06 assertions PASSED.\n");
    return 0;
}
