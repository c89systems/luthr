/* Process CPU sampling for Linux benchmark diagnostics. */
#define _GNU_SOURCE
#include <link.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

enum { CAPACITY = 16384 };
static _Atomic unsigned next_sample;
static _Atomic uintptr_t trace[CAPACITY];
static unsigned samples;
static unsigned symbolizable;
static const char *destination;
static char executable[4096];

_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_POINTER_LOCK_FREE == 2,
               "the signal handler requires lock-free atomics");

static void record_pc(int signal, siginfo_t *info, void *saved_context) {
  const ucontext_t *context = saved_context;
  unsigned index =
      atomic_fetch_add_explicit(&next_sample, 1, memory_order_relaxed);
  uintptr_t pc;
  (void)signal;
  (void)info;
#if defined(__aarch64__)
  pc = context->uc_mcontext.pc;
#elif defined(__arm__)
  pc = context->uc_mcontext.arm_pc;
#elif defined(__x86_64__)
  pc = (uintptr_t)context->uc_mcontext.gregs[REG_RIP];
#else
#error Unsupported Linux benchmark sampler architecture
#endif
  if (index < CAPACITY)
    atomic_store_explicit(&trace[index], pc, memory_order_relaxed);
}

static int write_object(struct dl_phdr_info *object, size_t size,
                        void *opaque) {
  const char *path = *object->dlpi_name ? object->dlpi_name : executable;
  FILE *output = opaque;
  (void)size;
  for (unsigned segment = 0; segment < object->dlpi_phnum; segment++) {
    const ElfW(Phdr) *phdr = &object->dlpi_phdr[segment];
    if (phdr->p_type != PT_LOAD || !(phdr->p_flags & PF_X))
      continue;
    uintptr_t begin = object->dlpi_addr + phdr->p_vaddr;
    for (unsigned index = 0; index < samples; index++) {
      uintptr_t pc = atomic_load_explicit(&trace[index], memory_order_relaxed);
      if (pc >= begin && pc - begin < phdr->p_memsz) {
        fprintf(output, "%s\t0x%zx\n", path, (size_t)(pc - object->dlpi_addr));
        symbolizable++;
      }
    }
  }
  return 0;
}

__attribute__((constructor)) static void start_sampling(void) {
  struct sigaction action = {.sa_sigaction = record_pc,
                             .sa_flags = SA_SIGINFO | SA_RESTART};
  struct itimerval interval = {.it_interval.tv_usec = 2000,
                               .it_value.tv_usec = 2000};
  destination = getenv("LUTHR_BENCHMARK_PROFILE");
  if (destination == NULL)
    return;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGPROF, &action, NULL) != 0 ||
      setitimer(ITIMER_PROF, &interval, NULL) != 0)
    abort();
}

__attribute__((destructor)) static void stop_sampling(void) {
  struct itimerval stop = {0};
  if (destination == NULL)
    return;
  if (setitimer(ITIMER_PROF, &stop, NULL) != 0 ||
      readlink("/proc/self/exe", executable, sizeof(executable) - 1) < 0)
    abort();
  samples = atomic_load_explicit(&next_sample, memory_order_relaxed);
  if (samples > CAPACITY)
    samples = CAPACITY;
  FILE *output = fopen(destination, "w");
  if (output == NULL)
    abort();
  dl_iterate_phdr(write_object, output);
  for (unsigned index = symbolizable; index < samples; index++)
    fputs("[anonymous]\t0\n", output);
  if (ferror(output) || fclose(output) != 0)
    abort();
}
