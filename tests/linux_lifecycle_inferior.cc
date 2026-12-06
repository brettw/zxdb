#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

namespace {
volatile sig_atomic_t signals = 0;
void SignalHandler(int) { signals = signals + 1; }

// FaultFirst and PageFault each start with a two-byte instruction.
void SkipFault(int, siginfo_t*, void* context) {
#if defined(__aarch64__)
  static_cast<ucontext_t*>(context)->uc_mcontext.pc += 4;
#else
  static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP] += 2;
#endif
  signals = signals + 1;
}
}  // namespace

extern "C" __attribute__((naked, noinline)) void StepFirst() { asm volatile("nop\nnop\nret"); }

unsigned long step_first_address = reinterpret_cast<unsigned long>(&StepFirst);

// Hardware breakpoint and watchpoint targets.
uintptr_t loader_hook_address = 0;
volatile unsigned long watched = 0;
extern "C" char FirstWatchedStore;
uintptr_t first_watched_store_address = reinterpret_cast<uintptr_t>(&FirstWatchedStore);
volatile unsigned long watched_slots[5] = {};
extern "C" __attribute__((noinline)) void WatchStart() { asm volatile(""); }
extern "C" __attribute__((noinline)) void HardwareTarget() { asm volatile(""); }

#if defined(__aarch64__)
extern "C" __attribute__((naked, noinline)) void FaultFirst() { asm volatile("udf #0\nret"); }
extern "C" __attribute__((naked, noinline)) void PageFault(const void*) {
  asm volatile("ldr w0, [x0]\nret");
}
#else
extern "C" __attribute__((naked, noinline)) void FaultFirst() { asm volatile("ud2\nret"); }

extern "C" __attribute__((naked, noinline)) void PageFault(const void*) {
  asm volatile("movl (%rdi), %eax\nret");
}

#endif

unsigned long page_fault_address = reinterpret_cast<unsigned long>(&PageFault);

int main(int argc, char** argv) {
  if (argc < 2)
    return 2;
  if (!strcmp(argv[1], "shutdown") && argc == 3) {
    std::atomic<bool> done = false;
    auto worker = [&] {
      while (!done)
        usleep(1000);
    };
    std::thread first(worker), second(worker);
    std::ofstream(std::string(argv[2]) + ".ready") << getpid();
    StepFirst();
    StepFirst();  // A forgotten trap would terminate this now-untraced process.
    std::ifstream status("/proc/self/status");
    std::string key;
    int tracer = -1;
    while (status >> key) {
      if (key == "TracerPid:") {
        status >> tracer;
        break;
      }
      std::getline(status, key);
    }
    done = true;
    first.join();
    second.join();
#if defined(__aarch64__)
    bool restored = *reinterpret_cast<const uint32_t*>(&StepFirst) == 0xd503201f;
#else
    bool restored = *reinterpret_cast<const unsigned char*>(&StepFirst) == 0x90;
#endif
    if (tracer != 0 || !restored)
      return 6;
    std::ofstream(argv[2]) << "released";
  } else if (!strcmp(argv[1], "fault-step")) {
    struct sigaction action{};
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = SkipFault;
    sigaction(SIGILL, &action, nullptr);
    std::atomic<bool> done = false;
    std::thread peer([&] {
      while (!done)
        usleep(1000);
    });
    FaultFirst();
    done = true;
    peer.join();
    if (signals != 1)
      return 5;
  } else if (!strcmp(argv[1], "page-fault")) {
    void* page = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sigaction action{};
    action.sa_flags = SA_SIGINFO | SA_RESETHAND;
    action.sa_sigaction = SkipFault;
    if (page == MAP_FAILED || sigaction(SIGSEGV, &action, nullptr) != 0)
      return 3;
    PageFault(page);
    if (signals != 1)
      return 5;
    PageFault(page);  // SA_RESETHAND restored the fatal default disposition.
    return 6;
  } else if (!strcmp(argv[1], "group-stop")) {
    raise(SIGSTOP);
  } else if (!strcmp(argv[1], "stepi")) {
    StepFirst();
  } else if (!strcmp(argv[1], "loader-hook") && argc == 3) {
    for (auto* entry = _DYNAMIC; entry->d_tag != DT_NULL; ++entry) {
      if (entry->d_tag == DT_DEBUG)
        loader_hook_address = reinterpret_cast<r_debug*>(entry->d_un.d_ptr)->r_brk;
    }
    StepFirst();
    void* library = dlopen(argv[2], RTLD_NOW);
    if (!library || dlclose(library))
      return 3;
  } else if (!strcmp(argv[1], "threads")) {
    std::thread first([] {});
    std::thread second([] {});
    first.join();
    second.join();
  } else if (!strcmp(argv[1], "leader-exit")) {
    std::thread([] {
      usleep(20000);
      _exit(7);
    }).detach();
    pthread_exit(nullptr);
  } else if (!strcmp(argv[1], "clone-process") || !strncmp(argv[1], "clone-vm", 8)) {
    size_t size = 1024 * 1024;
    void* stack = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED)
      return 3;
    const bool shared = strcmp(argv[1], "clone-process") != 0;
    const bool split = !strncmp(argv[1], "clone-vm-parent-", 16);
    const bool breakpoint = !strcmp(argv[1], "clone-vm-breakpoint");
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    if ((split || breakpoint) && sigprocmask(SIG_BLOCK, &set, nullptr) != 0)
      return 3;
    auto run_child = [](void* argument) {
      auto args = static_cast<char**>(argument);
      if (!strcmp(args[1], "clone-vm-parent-stopped")) {
        StepFirst();
        return write(STDOUT_FILENO, "survivor resumed\n", 17) == 17 ? 7 : 3;
      }
      if (!strcmp(args[1], "clone-vm-parent-vfork")) {
        pid_t original = getppid();
        pid_t child = vfork();
        if (child == 0) {
          kill(original, SIGKILL);
          // Stay in the shared image until the tracer reaps the original leader.
          for (int i = 0; i != 3000; ++i) {
            if (kill(original, 0) < 0)
              _exit(7);
            usleep(1000);
          }
          _exit(3);
        }
        int status;
        if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 7)
          return 3;
      }
      if (!strcmp(args[1], "clone-vm-exec")) {
        execl(args[0], args[0], "output", nullptr);
        return 3;
      }
      if (!strncmp(args[1], "clone-vm-parent-", 16) || !strcmp(args[1], "clone-vm-breakpoint")) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        int sig;
        if (sigwait(&set, &sig) != 0)
          return 3;
        StepFirst();
      }
      return 7;
    };
    int flags = (shared ? CLONE_VM : 0) | (breakpoint ? SIGCHLD : 0);
    pid_t pid = clone(run_child, static_cast<char*>(stack) + size, flags, argv);
    if (pid < 0)
      return 3;
    if (split) {
      if (!strcmp(argv[1], "clone-vm-parent-stopped")) {
        HardwareTarget();
        _exit(21);
      }
      if (!strcmp(argv[1], "clone-vm-parent-vfork")) {
        for (;;)
          pause();
      }
      if (!strcmp(argv[1], "clone-vm-parent-exit"))
        _exit(7);
      char child_pid[32];
      snprintf(child_pid, sizeof(child_pid), "%d", pid);
      const char* mode =
          !strcmp(argv[1], "clone-vm-parent-breakpoint") ? "wake-child" : "wait-child";
      execl(argv[0], argv[0], mode, child_pid, nullptr);
      return 3;
    }
    if (breakpoint && kill(pid, SIGUSR1) < 0)
      return 3;
    int status;
    if (waitpid(pid, &status, __WALL) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 7)
      return 3;
    if (breakpoint)
      StepFirst();
    munmap(stack, size);
  } else if ((!strcmp(argv[1], "wait-child") || !strcmp(argv[1], "wake-child")) && argc == 3) {
    bool wake_child = !strcmp(argv[1], "wake-child");
    if (wake_child && kill(atoi(argv[2]), SIGUSR1) < 0)
      return 3;
    int status;
    if (waitpid(atoi(argv[2]), &status, __WALL) < 0 || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 7)
      return 3;
    if (wake_child)
      StepFirst();
  } else if (!strcmp(argv[1], "fork")) {
    pid_t pid = fork();
    if (pid == 0)
      _exit(7);
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 7)
      return 3;
  } else if (!strcmp(argv[1], "vfork") || !strcmp(argv[1], "vfork-exit")) {
    bool exec_child = !strcmp(argv[1], "vfork");
    pid_t pid = vfork();
    if (pid == 0) {
      if (exec_child)
        execl(argv[0], argv[0], "output", nullptr);
      _exit(7);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 7)
      return 3;
    StepFirst();
  } else if (!strcmp(argv[1], "signal")) {
    if (argc >= 3) {
#ifdef LM_ID_NEWLM
      void* library = dlmopen(LM_ID_NEWLM, argv[2], RTLD_NOW);
#else
      void* library = dlopen(argv[2], RTLD_NOW);
#endif
      if (!library)
        return 3;
    }
    // Leave a second library on the loader list with its ELF header unmapped.
    if (argc == 4) {
      void* partial = dlopen(argv[3], RTLD_NOW);
      Dl_info info;
      if (!partial || !dladdr(dlsym(partial, "LibValue"), &info))
        return 3;
      auto base = reinterpret_cast<uintptr_t>(info.dli_fbase);
      const auto* elf = static_cast<const ElfW(Ehdr)*>(info.dli_fbase);
      const auto* phdr = reinterpret_cast<const ElfW(Phdr)*>(base + elf->e_phoff);
      // Segments with different permissions can map the same first page of the file.
      // Copy the headers before unmapping the page that contains them.
      std::vector<ElfW(Phdr)> headers(phdr, phdr + elf->e_phnum);
      size_t page_size = getpagesize();
      for (const auto& segment : headers) {
        if (segment.p_type == PT_LOAD && segment.p_filesz && segment.p_offset < page_size &&
            munmap(reinterpret_cast<void*>(base + segment.p_vaddr - segment.p_offset), page_size))
          return 3;
      }
    }
    signal(SIGUSR1, SignalHandler);
    raise(SIGUSR1);
    _exit(signals == 1 ? 7 : 4);
  } else if (!strcmp(argv[1], "trap")) {
    signal(SIGTRAP, SignalHandler);
#if defined(__aarch64__)
    struct sigaction trap{};
    trap.sa_flags = SA_SIGINFO;
    trap.sa_sigaction = [](int, siginfo_t* info, void* context) {
      auto& pc = static_cast<ucontext_t*>(context)->uc_mcontext.pc;
      if (info->si_code == TRAP_BRKPT) {
        if (*reinterpret_cast<const uint32_t*>(pc) != 0xd4200000)
          _exit(5);
        pc += 4;
      }
      signals = signals + 1;
    };
    sigaction(SIGTRAP, &trap, nullptr);
    asm volatile("brk #0\nbrk #0");
#else
    asm volatile(".byte 0xf1");
    asm volatile("int3");
#endif
    raise(SIGTRAP);
    if (signals != 3)
      return 5;
  } else if (!strcmp(argv[1], "exec-same")) {
    StepFirst();
    execl(argv[0], argv[0], "stepi", nullptr);
    return 6;
  } else if (!strcmp(argv[1], "exec")) {
    execl(argv[0], argv[0], "threads", nullptr);
    return 6;
  } else if (!strcmp(argv[1], "worker-exec")) {
    std::thread([&] {
      execl(argv[0], argv[0], "threads", nullptr);
      _exit(6);
    }).join();
  } else if (!strcmp(argv[1], "hardware")) {
    WatchStart();
    // Keep the three stores adjacent regardless of compiler or optimization level.
#if defined(__aarch64__)
    asm volatile(
        ".globl FirstWatchedStore\nFirstWatchedStore:\nstr %x1, %0\nstr %x2, %0\nstr %x3, %0"
        : "=m"(watched)
        : "r"(1ul), "r"(2ul), "r"(3ul));
#else
    asm volatile(
        ".globl FirstWatchedStore\nFirstWatchedStore:\nmovq $1, %0\nmovq $2, %0\nmovq $3, %0"
        : "=m"(watched));
#endif
    HardwareTarget();
    HardwareTarget();
    std::thread([] { watched = 4; }).join();
    execl(argv[0], argv[0], "hardware-exec", nullptr);
    return 6;
  } else if (!strcmp(argv[1], "hardware-exec")) {
    HardwareTarget();
  } else if (!strcmp(argv[1], "hardware-slots")) {
    WatchStart();
    for (auto& slot : watched_slots)
      slot = 1;
  } else if (!strcmp(argv[1], "output")) {
    write(STDOUT_FILENO, "final stdout sentinel\n", 22);
    write(STDERR_FILENO, "final stderr sentinel\n", 22);
  } else {
    return 2;
  }
  return 7;
}
