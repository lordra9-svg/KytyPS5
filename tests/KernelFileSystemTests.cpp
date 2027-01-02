#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "common/emulatorConfig.h"
#include "common/archive.h"
#include "common/file.h"
#include "ArchiveTestFixture.h"
#include "FileTimeTestUtil.h"
#include "common/logging/log.h"
#include "common/platform/sysFileIO.h"
#include "common/renameRecovery.h"
#include "common/singleton.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "common/stringUtils.h"
#include "graphics/presentation/window/windowInternal.h"
#include "kernel/eventQueue.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"
#include "libs/network.h"
#include "loader/additionalContent.h"
#include "loader/runtimeLinker.h"
#include "loader/symbolDatabase.h"

#include <algorithm>
#include <array>
#include <atomic>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace Libs::LibKernelApr {
void InitLibKernel_1_Apr(Loader::SymbolDatabase *symbols);
}

namespace Libs {
void InitLibKernel_1(Loader::SymbolDatabase *symbols);
void InitSysmodule_1(Loader::SymbolDatabase *symbols);
void InitSystemService_1(Loader::SymbolDatabase *symbols);
void InitAppContent_1(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibAmpr {
void InitAmpr_1(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibAudioPropagation {
void InitAudio_1_AudioPropagation(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibNet {
void InitNet_1_Net(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibNpWebApi2 {
void InitNet_1_NpWebApi2(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibNpSessionSignaling {
void InitNet_1_NpSessionSignaling(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibNpCommerce {
void InitNet_1_NpCommerce(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibNpAuth {
void InitNet_1_NpAuth(Loader::SymbolDatabase *symbols);
}

namespace Libs::LibNpEntitlementAccess {
void InitNet_1_NpEntitlementAccess(Loader::SymbolDatabase *symbols);
}

namespace {

namespace FileSystem = Libs::LibKernel::FileSystem;

void Check(bool value, const char *text) {
  if (!value) {
    std::fprintf(stderr, "KernelFileSystemTests: failed: %s\n", text);
    std::abort();
  }
}

template <typename Predicate>
void WaitForMutexTest(Predicate ready) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!ready()) {
    Check(std::chrono::steady_clock::now() < deadline, "mutex waiter made progress");
    std::this_thread::yield();
  }
}

struct SignalExports {
  int(KYTY_SYSV_ABI *install)(int, void *);
  int(KYTY_SYSV_ABI *remove)(int);
  int(KYTY_SYSV_ABI *raise)(Libs::LibKernel::Pthread, int);
};

SignalExports ResolveSignalExports() {
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  auto find = [&](const char *nid) {
    const auto *symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "signal exports resolve");
    return symbol->vaddr;
  };
  return {reinterpret_cast<decltype(SignalExports::install)>(find("WkwEd3N7w0Y")),
          reinterpret_cast<decltype(SignalExports::remove)>(find("Qhv5ARAoOEc")),
          reinterpret_cast<decltype(SignalExports::raise)>(find("il03nluKfMk"))};
}

// Waits until a guest thread's host thread sleeps in a blocking call.
void WaitUntilSleeping(Libs::LibKernel::Pthread thread) {
  const auto path = "/proc/self/task/" +
                    std::to_string(Libs::LibKernel::PthreadGetHostThreadId(thread)) + "/stat";
  WaitForMutexTest([&] {
    std::ifstream stat(path);
    std::string line;
    std::getline(stat, line);
    const auto state = line.rfind(") ");
    return state != std::string::npos && line[state + 2] == 'S';
  });
}

void TestStaticRwlockDestroy() {
  using namespace Libs::LibKernel;
  PthreadRwlock rwlock = nullptr;
  Check(PthreadRwlockDestroy(nullptr) == KERNEL_ERROR_EINVAL &&
            PthreadRwlockDestroy(&rwlock) == OK && rwlock == nullptr,
        "destroy an untouched static rwlock without allocating it");
  Check(PthreadRwlockRdlock(&rwlock) == OK && PthreadRwlockUnlock(&rwlock) == OK &&
            PthreadRwlockDestroy(&rwlock) == OK,
        "static rwlock remains usable after destroying its untouched initializer");
}

struct MutexWaiter {
  Libs::LibKernel::PthreadMutex *mutex;
  Libs::LibKernel::KernelUseconds timeout = 0;
  bool cancel = false;
  Libs::LibKernel::Pthread thread = nullptr;
  std::vector<uint8_t> stack = std::vector<uint8_t>(1024 * 1024);
  std::atomic<unsigned> parked{0}, resume{0};
  std::atomic<bool> locking{false}, acquired{false}, release{false}, finished{false};
  int result = 0;
};

thread_local MutexWaiter *current_mutex_waiter = nullptr;

void KYTY_SYSV_ABI ParkMutexWaiter(int, void *) {
  auto &waiter = *current_mutex_waiter;
  const auto ticket = waiter.parked.fetch_add(1) + 1;
  WaitForMutexTest([&] { return waiter.resume.load() >= ticket; });
}

void *KYTY_SYSV_ABI RunMutexWaiter(void *arg) {
  using namespace Libs::LibKernel;
  auto &waiter = *static_cast<MutexWaiter *>(arg);
  current_mutex_waiter = &waiter;
  waiter.locking = true;
  waiter.result = waiter.timeout == 0 ? PthreadMutexLock(waiter.mutex)
                                      : PthreadMutexTimedlock(waiter.mutex, waiter.timeout);
  if (waiter.result == OK) {
    waiter.acquired = true;
    WaitForMutexTest([&] { return waiter.release.load(); });
    Check(PthreadMutexUnlock(waiter.mutex) == OK, "waiter unlocks owned mutex");
  }
  waiter.finished = true;
  if (waiter.cancel) {
    PthreadTestcancel();
    Check(false, "deferred mutex waiter cancellation remains pending");
  }
  return nullptr;
}

// Parks a waiter that sleeps in the contended lock, after it enqueued itself.
void ParkInLockWait(const SignalExports &signals, MutexWaiter &waiter) {
  WaitUntilSleeping(waiter.thread);
  const auto ticket = waiter.parked.load() + 1;
  Check(signals.raise(waiter.thread, 30) == OK, "raise a signal on the mutex waiter");
  WaitForMutexTest([&] { return waiter.parked.load() == ticket; });
}

void QueueMutexWaiter(const SignalExports &signals, MutexWaiter &waiter) {
  using namespace Libs::LibKernel;
  PthreadAttr attr = nullptr;
  Check(PthreadAttrInit(&attr) == OK &&
            PthreadAttrSetstack(&attr, waiter.stack.data(), waiter.stack.size()) == OK &&
            PthreadCreate(&waiter.thread, &attr, RunMutexWaiter, &waiter, "MutexTest") == OK &&
            PthreadAttrDestroy(&attr) == OK,
        "create guest mutex waiter");
  WaitForMutexTest([&] { return waiter.locking.load(); });
  // Holding the handler proves queue order without letting the waiter acquire.
  ParkInLockWait(signals, waiter);
}

void TestMutexHandoff() {
  using namespace Libs::LibKernel;
  Common::Singleton<Loader::RuntimeLinker>::Instance();
  Initialize();
  PthreadInitSelfForMainThread();
  const auto signals = ResolveSignalExports();
  Check(signals.install(30, reinterpret_cast<void *>(ParkMutexWaiter)) == OK,
        "install mutex test signal");

  PthreadMutexattr attr = nullptr;
  Check(PthreadMutexattrInit(&attr) == OK && PthreadMutexattrSettype(&attr, 2) == OK,
        "create recursive mutex attributes");
  for (unsigned timed = 0; timed < 3; ++timed) {
    PthreadMutex mutex = nullptr;
    Check(PthreadMutexInit(&mutex, &attr, "MutexHandoff") == OK &&
              PthreadMutexLock(&mutex) == OK && PthreadMutexLock(&mutex) == OK,
          "lock recursive mutex twice");
    std::array<MutexWaiter, 3> waiters{{{&mutex}, {&mutex}, {&mutex}}};
    // Long enough for the timed waiter to park before it expires.
    waiters[timed].timeout = 200000;
    for (auto &waiter : waiters) {
      QueueMutexWaiter(signals, waiter);
    }
    waiters[timed].resume = 1;
    Check(PthreadJoin(waiters[timed].thread, nullptr) == OK &&
              waiters[timed].result == KERNEL_ERROR_ETIMEDOUT,
          "timed waiter unlinks from queue head, middle and tail");
    Check(PthreadMutexUnlock(&mutex) == OK && PthreadMutexTrylock(&mutex) == OK &&
              PthreadMutexUnlock(&mutex) == OK,
          "partial recursive unlock retains ownership");
    Check(PthreadMutexUnlock(&mutex) == OK &&
              PthreadMutexTrylock(&mutex) == KERNEL_ERROR_EBUSY,
          "unlock reserves ownership before queued waiter runs");
    for (auto &waiter : waiters) {
      if (&waiter == &waiters[timed]) {
        continue;
      }
      waiter.resume = 1;
      WaitForMutexTest([&] { return waiter.acquired.load(); });
      Check(PthreadMutexTrylock(&mutex) == KERNEL_ERROR_EBUSY, "FIFO waiter owns mutex");
      waiter.release = true;
      WaitForMutexTest([&] { return waiter.finished.load(); });
      Check(PthreadJoin(waiter.thread, nullptr) == OK && waiter.result == OK,
            "FIFO waiter completes");
    }
    Check(PthreadMutexLock(&mutex) == OK && PthreadMutexUnlock(&mutex) == OK &&
              PthreadMutexDestroy(&mutex) == OK,
          "mutex remains usable after timed waiter removal");
  }
  Check(PthreadMutexattrDestroy(&attr) == OK, "destroy recursive mutex attributes");

  PthreadMutex mutex = nullptr;
  Check(PthreadMutexInit(&mutex, nullptr, "MutexCancel") == OK &&
            PthreadMutexLock(&mutex) == OK &&
            PthreadMutexTimedlock(&mutex, 5000) == KERNEL_ERROR_EDEADLK,
        "nonrecursive self timed lock reports deadlock");
  MutexWaiter waiter{&mutex};
  waiter.cancel = true;
  QueueMutexWaiter(signals, waiter);
  Check(PthreadCancel(waiter.thread) == OK, "cancel queued mutex waiter");
  waiter.resume = 1;
  ParkInLockWait(signals, waiter);
  Check(PthreadMutexUnlock(&mutex) == OK &&
            PthreadMutexTrylock(&mutex) == KERNEL_ERROR_EBUSY,
        "canceled waiter retains its queue position");
  waiter.release = true;
  waiter.resume = 2;
  void *result = nullptr;
  Check(PthreadJoin(waiter.thread, &result) == OK &&
            result == reinterpret_cast<void *>(-1) && waiter.acquired && waiter.finished,
        "mutex lock defers cancellation until explicit cancellation point");
  Check(PthreadMutexLock(&mutex) == OK && PthreadMutexUnlock(&mutex) == OK &&
            PthreadMutexDestroy(&mutex) == OK && signals.remove(30) == OK,
        "mutex remains usable after waiter cancellation");
}

std::atomic<int> dispatched_signals{0}, sleepers_started{0};
std::atomic<bool> release_signal{false}, stop_sleepers{false};
std::atomic<Libs::LibKernel::Pthread> handler_child{nullptr};

void KYTY_SYSV_ABI CountDispatchedSignal(int, void *) { dispatched_signals++; }

// Sleeps in guest waits until released.
void KYTY_SYSV_ABI HoldSignal(int, void *) {
  dispatched_signals++;
  while (!release_signal) {
    Libs::LibKernel::KernelUsleep(1000);
  }
}

// Raises again on a thread whose HoldSignal runs and checks the raise waits for it to return.
void CheckRaiseWaitsForHeldHandler(const SignalExports &signals, Libs::LibKernel::Pthread thread) {
  WaitForMutexTest([] { return dispatched_signals.load() == 1; });
  Check(signals.raise(thread, 30) == OK, "raise a signal during its handler");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  Check(dispatched_signals.load() == 1, "a raise during the handler waits until it returns");
  release_signal = true;
  WaitForMutexTest([] { return dispatched_signals.load() == 2; });
}

void *KYTY_SYSV_ABI SleepUntilStopped(void *) {
  sleepers_started++;
  while (!stop_sleepers) {
    Libs::LibKernel::KernelUsleep(1000);
  }
  return nullptr;
}

Libs::LibKernel::Pthread StartSleeper() {
  Libs::LibKernel::Pthread sleeper = nullptr;
  const auto started = sleepers_started.load();
  Check(Libs::LibKernel::PthreadCreate(&sleeper, nullptr, SleepUntilStopped, nullptr,
                                       "Sleeper") == OK,
        "create a sleeping guest thread");
  WaitForMutexTest([&] { return sleepers_started.load() > started; });
  return sleeper;
}

void KYTY_SYSV_ABI CreateSleeperInHandler(int, void *) { handler_child = StartSleeper(); }

void TestSignalWaitsForRunningHandler() {
  using namespace Libs::LibKernel;
  const auto signals = ResolveSignalExports();
  Check(signals.install(30, reinterpret_cast<void *>(HoldSignal)) == OK,
        "install holding signal handler");
  auto *sleeper = StartSleeper();
  Check(signals.raise(sleeper, 30) == OK, "raise a signal on a sleeping thread");
  CheckRaiseWaitsForHeldHandler(signals, sleeper);
  stop_sleepers = true;
  Check(PthreadJoin(sleeper, nullptr) == OK && signals.remove(30) == OK,
        "stop the signaled thread");
}

void *KYTY_SYSV_ABI RaiseOnSelf(void *arg) {
  const auto &signals = *static_cast<const SignalExports *>(arg);
  Check(signals.raise(Libs::LibKernel::PthreadSelf(), 30) == OK,
        "raise a signal on the current thread");
  return nullptr;
}

void TestSelfRaiseHoldsOtherRaises() {
  using namespace Libs::LibKernel;
  auto signals = ResolveSignalExports();
  dispatched_signals = 0;
  release_signal = false;
  Check(signals.install(30, reinterpret_cast<void *>(HoldSignal)) == OK,
        "install holding signal handler");
  Pthread raiser = nullptr;
  Check(PthreadCreate(&raiser, nullptr, RaiseOnSelf, &signals, "SelfRaiser") == OK,
        "create a self-raising thread");
  CheckRaiseWaitsForHeldHandler(signals, raiser);
  Check(PthreadJoin(raiser, nullptr) == OK && signals.remove(30) == OK,
        "stop the self-raising thread");
}

void TestThreadCreatedInHandlerTakesSignals() {
  using namespace Libs::LibKernel;
  const auto signals = ResolveSignalExports();
  dispatched_signals = 0;
  stop_sleepers = false;
  Check(signals.install(30, reinterpret_cast<void *>(CreateSleeperInHandler)) == OK,
        "install thread-creating signal handler");
  auto *parent = StartSleeper();
  Check(signals.raise(parent, 30) == OK, "raise a signal that creates a thread");
  WaitForMutexTest([] { return handler_child.load() != nullptr; });
  Check(signals.remove(30) == OK &&
            signals.install(30, reinterpret_cast<void *>(CountDispatchedSignal)) == OK,
        "install counting signal handler");
  // The child starts with the dispatch signal its creator blocked inside the handler.
  Check(signals.raise(handler_child, 30) == OK, "raise a signal on the child");
  WaitForMutexTest([] { return dispatched_signals.load() == 1; });
  stop_sleepers = true;
  Check(PthreadJoin(parent, nullptr) == OK && PthreadJoin(handler_child, nullptr) == OK &&
            signals.remove(30) == OK,
        "stop the parent and child threads");
}

void *KYTY_SYSV_ABI ReturnFromGuestThread(void *) { return nullptr; }

void TestExitedThreadLifetime() {
  using namespace Libs::LibKernel;
  Pthread exiting = nullptr;
  Check(PthreadCreate(&exiting, nullptr, ReturnFromGuestThread, nullptr, "Exiting") == OK,
        "create exiting guest thread");
  WaitForMutexTest([&] {
    PthreadQueuePendingSignal(exiting, 30);
    return !PthreadTakePendingSignal(exiting, 30);
  });
  Check(PthreadJoin(exiting, nullptr) == OK && !PthreadHasPendingSignal(exiting, 30),
        "joining clears signals the exiting thread did not take");

  stop_sleepers = false;
  auto *successor = StartSleeper();
  const auto canceled = PthreadCancel(exiting);
  stop_sleepers = true;
  void *result = nullptr;
  Check(PthreadJoin(successor, &result) == OK && result == nullptr &&
            canceled == KERNEL_ERROR_ESRCH,
        "canceling a joined thread leaves its successor running");
}

class TempDirectory {
public:
  TempDirectory() {
    const auto unique =
        std::chrono::steady_clock::now().time_since_epoch().count();
    m_path = std::filesystem::temp_directory_path() /
             ("kyty_kernel_file_system_" + std::to_string(unique));
    Check(std::filesystem::create_directories(m_path),
          "create temporary directory");
  }

  ~TempDirectory() {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }

  [[nodiscard]] const std::filesystem::path &Path() const { return m_path; }

  KYTY_CLASS_NO_COPY(TempDirectory);

private:
  std::filesystem::path m_path;
};

void CheckOpenFileCoherence(const std::filesystem::path& root) {
  const auto path = root / "open-file-coherence.dat";
  Common::File writer;
  Check(writer.Create(path), "create shared file fixture");
  uint32_t count = 0;
  writer.Write("abcdef", 6, &count);
  Check(count == 6 && Common::File::Size(path) == 6,
        "created file writes are visible before flush or close");

  Common::File reader(path, Common::File::Mode::Read);
  Common::File update(path, Common::File::Mode::Write);
  Check(!reader.IsInvalid() && !update.IsInvalid(), "open independent file handles");
  std::array<char, 2> bytes {};
  reader.Read(bytes.data(), 1, &count);
  Check(count == 1 && bytes[0] == 'a' && update.Seek(1),
        "prime sequential read and position independent writer");
  update.Write("XY", 2, &count);
  Check(count == 2, "overwrite bytes through write handle");
  reader.Read(bytes.data(), bytes.size(), &count);
  Check(count == bytes.size() && std::memcmp(bytes.data(), "XY", bytes.size()) == 0,
        "sequential reader observes another handle's writes without seeking");

  Common::File read_write(path, Common::File::Mode::ReadWrite);
  Check(!read_write.IsInvalid() && read_write.Seek(3), "open read-write handle");
  read_write.Write("Z", 1, &count);
  Check(count == 1, "overwrite through read-write handle");
  reader.Read(bytes.data(), 1, &count);
  Check(count == 1 && bytes[0] == 'Z', "read-write handle changes are immediately visible");

  writer.Write("g", 1, &count);
  Check(count == 1 && writer.Tell() == 7, "extend through the original writer");
  std::error_code error;
  std::filesystem::resize_file(path, 2, error);
  Check(!error && writer.Tell() == 7 && Common::File::Size(path) == 2,
        "path resize preserves an open writer's position");
  writer.Close();
  update.Close();
  read_write.Close();
  Check(Common::File::Size(path) == 2,
        "closing existing writers cannot undo a path truncation");
}

void CheckSaveRename(const std::filesystem::path &root,
                     std::string_view payload) {
  constexpr char Source[] = "/savedata0/STEMP000.DAT";
  constexpr char Target[] = "/savedata0/SDATA000.DAT";
  constexpr char Suffix[] = "-after-rename";

  const int fd = FileSystem::KernelOpen(Source, 0x601, 0777);
  Check(fd >= 3, "open temporary save file");
  Check(FileSystem::KernelWrite(fd, payload.data(), payload.size()) ==
            payload.size(),
        "write save payload");
  Check(FileSystem::KernelRename(Source, Target) == OK,
        "rename open save file");
  Check(FileSystem::KernelWrite(fd, Suffix, sizeof(Suffix) - 1) ==
            sizeof(Suffix) - 1,
        "write through renamed descriptor");
  Check(FileSystem::KernelClose(fd) == OK, "close renamed descriptor");

  Common::File result(root / "SDATA000.DAT", Common::File::Mode::Read);
  Check(!result.IsInvalid(), "open renamed save file");
  const auto data = result.ReadWholeBuffer();
  const std::string expected = std::string(payload) + Suffix;
  Check(data.size() == expected.size(), "renamed save size");
  Check(std::memcmp(data.data(), expected.data(), expected.size()) == 0,
        "renamed save contents");
}

void TestPosixRename(const std::filesystem::path &root) {
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto* symbol = symbols.Find(
      {"NN01qLRhiqU", "Posix", "libkernel", Loader::SymbolType::Func});
  Check(symbol != nullptr, "POSIX rename export resolves");
  const auto rename =
      reinterpret_cast<int (KYTY_SYSV_ABI *)(const char*, const char*)>(symbol->vaddr);
  Check(rename("/savedata0/SDATA000.DAT", "/savedata0/POSIX000.DAT") == 0 &&
            std::filesystem::exists(root / "POSIX000.DAT"),
        "POSIX rename moves a save file");
  Check(rename("/savedata0/SDATA000.DAT", "/savedata0/POSIX001.DAT") == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_ENOENT,
        "POSIX rename of a missing file reports ENOENT");
}

void TestRelativeMountRenameStaging(const std::filesystem::path &root) {
  struct WorkingDirectoryGuard {
    std::filesystem::path original;
    explicit WorkingDirectoryGuard(const std::filesystem::path &path)
        : original(path) {}
    ~WorkingDirectoryGuard() {
      std::error_code error;
      std::filesystem::current_path(original, error);
    }
    WorkingDirectoryGuard(const WorkingDirectoryGuard &) = delete;
    WorkingDirectoryGuard &operator=(const WorkingDirectoryGuard &) = delete;
  };

  std::error_code error;
  const auto original_cwd = std::filesystem::current_path(error);
  Check(!error && !original_cwd.empty(),
        "capture working directory before relative mount rename");
  WorkingDirectoryGuard restore_cwd(original_cwd);

  const auto parent = root / "utimes-relative-mount-parent";
  const auto mount_dir = parent / "relmount";
  const auto replay_dir = mount_dir / "replay";
  std::filesystem::create_directories(mount_dir / "sub");
  std::filesystem::create_directories(replay_dir);
  std::filesystem::current_path(parent, error);
  Check(!error, "enter relative mount parent directory");

  const auto has_recovery_name = [](const std::filesystem::path &directory) {
    std::error_code scan_error;
    for (std::filesystem::directory_iterator entry(directory, scan_error), end;
         !scan_error && entry != end; entry.increment(scan_error)) {
      if (Common::IsRenameRecoveryName(Common::PathToString(entry->path().filename()))) {
        return true;
      }
    }
    return static_cast<bool>(scan_error);
  };

  FileSystem::Mount("relmount", "/utimesrel");
  const int source_fd = FileSystem::KernelOpen("/utimesrel/source", 0x602, 0777);
  Check(source_fd >= 3 && FileSystem::KernelWrite(source_fd, "new", 3) == 3 &&
            FileSystem::KernelClose(source_fd) == OK,
        "create relative mount rename source");
  const int destination_fd =
      FileSystem::KernelOpen("/utimesrel/destination", 0x602, 0777);
  Check(destination_fd >= 3 && FileSystem::KernelWrite(destination_fd, "old", 3) == 3 &&
            FileSystem::KernelClose(destination_fd) == OK,
        "create relative mount rename destination");
  const auto read_contents = [](const std::filesystem::path &path) {
    Common::File file(path, Common::File::Mode::Read);
    if (file.IsInvalid()) {
      return std::string();
    }
    const auto data = file.ReadWholeBuffer();
    if (data.empty()) {
      return std::string();
    }
    return std::string(reinterpret_cast<const char *>(data.data()), data.size());
  };
  Check(FileSystem::KernelRename("/utimesrel/source", "/utimesrel/destination") == OK &&
            !std::filesystem::exists(mount_dir / "source") &&
            std::filesystem::is_regular_file(mount_dir / "destination") &&
            std::filesystem::file_size(mount_dir / "destination") == 3 &&
            read_contents(mount_dir / "destination") == "new",
        "staged overwrite rename succeeds through a relative mount path");

  const int cross_source_fd =
      FileSystem::KernelOpen("/utimesrel/sub/source", 0x602, 0777);
  Check(cross_source_fd >= 3 &&
            FileSystem::KernelWrite(cross_source_fd, "cross", 5) == 5 &&
            FileSystem::KernelClose(cross_source_fd) == OK,
        "create relative mount cross-directory rename source");
  Check(FileSystem::KernelRename("/utimesrel/sub/source", "/utimesrel/destination") ==
                OK &&
            !std::filesystem::exists(mount_dir / "sub" / "source") &&
            std::filesystem::is_regular_file(mount_dir / "destination") &&
            std::filesystem::file_size(mount_dir / "destination") == 5 &&
            read_contents(mount_dir / "destination") == "cross",
        "cross-directory staged rename succeeds through a relative mount path");
  Check(!has_recovery_name(mount_dir) && !has_recovery_name(mount_dir / "sub"),
        "relative mount staged renames leave no recovery artifacts");

  const auto create_unresolved_rolling_back_fixture =
      [&](const std::filesystem::path &directory,
          const std::filesystem::path &recorded_source_path) {
        std::filesystem::create_directories(directory);
        const auto source = directory / "source";
        const auto destination = directory / "destination.dat";
        const auto backup = directory / ".kyty-rename-0";
        const auto meta = directory / ".kyty-rename-0.meta";
        Common::File source_file;
        Common::File backup_file;
        Check(source_file.Create(source) && backup_file.Create(backup),
              "create unresolved rolling-back fixture files");
        uint32_t written = 0;
        backup_file.Write("old", 3, &written);
        backup_file.Close();
        source_file.Close();
        sys_file_identity_t source_identity {};
        sys_file_identity_t backup_identity {};
        const bool ready =
            SysFileGetEntryIdentity(source, source_identity) &&
            SysFileGetEntryIdentity(backup, backup_identity);
        const auto recorded_source =
            Common::ResolveRenameBindingDestination(recorded_source_path);
        Check(ready && !recorded_source.empty() && recorded_source.is_absolute(),
              "resolve unresolved rolling-back source path");
        const std::string destination_name = "destination.dat";
        const std::string source_string = Common::PathToString(recorded_source);
        const std::string meta_contents =
            "kyty-rename-v2\nstate=rolling_back\nsource_identity=1\nsource_device=" +
            std::to_string(source_identity.device) + "\nsource_inode=" +
            std::to_string(source_identity.inode) +
            "\nbackup_identity=1\nbackup_device=" +
            std::to_string(backup_identity.device) + "\nbackup_inode=" +
            std::to_string(backup_identity.inode) + "\ndestination_length=" +
            std::to_string(destination_name.size()) + "\nsource_length=" +
            std::to_string(source_string.size()) + "\n" + destination_name +
            source_string;
        Common::File meta_file;
        Check(meta_file.Create(meta), "create unresolved rolling-back fixture metadata");
        meta_file.Write(meta_contents.data(),
                        static_cast<uint32_t>(meta_contents.size()), &written);
        meta_file.Close();
        {
          Common::File foreign;
          uint32_t foreign_written = 0;
          const bool foreign_created = foreign.Create(directory / "foreign.staging");
          if (foreign_created) {
            foreign.Write("xy", 2, &foreign_written);
          }
          Check(foreign_created && foreign_written == 2,
                "create foreign destination entry for unresolved rolling-back fixture");
          foreign.Close();
        }
        sys_file_identity_t foreign_identity {};
        Check(SysFileGetEntryIdentity(directory / "foreign.staging", foreign_identity),
              "read foreign destination identity for unresolved rolling-back fixture");
        std::filesystem::remove(source);
        std::error_code rename_error;
        std::filesystem::rename(directory / "foreign.staging", destination, rename_error);
        Check(!rename_error,
              "move foreign destination entry into place for unresolved rolling-back fixture");
      };

  const auto unresolved_dir = mount_dir / "unresolved";
  const auto unresolved_source = unresolved_dir / "source";
  const auto unresolved_backup = unresolved_dir / ".kyty-rename-0";
  const auto unresolved_meta = unresolved_dir / ".kyty-rename-0.meta";
  create_unresolved_rolling_back_fixture(
      unresolved_dir, std::filesystem::path("relmount") / "unresolved" / "source");
  const int unresolved_source_fd =
      FileSystem::KernelOpen("/utimesrel/unresolved/source", 0x202, 0666);
  Check(unresolved_source_fd == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(unresolved_source),
        "an absolute rolling-back source blocks mutations through a relative mount path");
  const int unresolved_child_fd =
      FileSystem::KernelOpen("/utimesrel/unresolved/source/child", 0x202, 0666);
  Check(unresolved_child_fd == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(unresolved_dir / "source" / "child"),
        "an absolute rolling-back source blocks descendant creation through a relative "
        "mount path");
  const int unresolved_sibling_fd = FileSystem::KernelOpen(
      "/utimesrel/unresolved/unrelated.dat", 0x202, 0666);
  Check(unresolved_sibling_fd >= 3 &&
            FileSystem::KernelClose(unresolved_sibling_fd) == OK &&
            std::filesystem::is_regular_file(unresolved_dir / "unrelated.dat") &&
            std::filesystem::is_regular_file(unresolved_backup) &&
            std::filesystem::exists(unresolved_meta),
        "unrelated entries stay mutable beside an unresolved rolling-back relative mount "
        "record");
  std::filesystem::remove_all(unresolved_dir);

  const auto dot_unresolved_dir = parent / "utimes-dot-unresolved";
  const auto dot_unresolved_source = dot_unresolved_dir / "source";
  const auto dot_unresolved_backup = dot_unresolved_dir / ".kyty-rename-0";
  const auto dot_unresolved_meta = dot_unresolved_dir / ".kyty-rename-0.meta";
  FileSystem::Mount(".", "/utimesdot");
  create_unresolved_rolling_back_fixture(
      dot_unresolved_dir, std::filesystem::path("utimes-dot-unresolved") / "source");
  const int dot_source_fd =
      FileSystem::KernelOpen("/utimesdot/utimes-dot-unresolved/source", 0x202, 0666);
  Check(dot_source_fd == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(dot_unresolved_source),
        "an absolute rolling-back source blocks mutations through a dot mount");
  const int dot_child_fd = FileSystem::KernelOpen(
      "/utimesdot/utimes-dot-unresolved/source/child", 0x202, 0666);
  Check(dot_child_fd == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(dot_unresolved_dir / "source" / "child"),
        "an absolute rolling-back source blocks descendant creation through a dot mount");
  const int dot_sibling_fd = FileSystem::KernelOpen(
      "/utimesdot/utimes-dot-unresolved/unrelated.dat", 0x202, 0666);
  Check(dot_sibling_fd >= 3 && FileSystem::KernelClose(dot_sibling_fd) == OK &&
            std::filesystem::is_regular_file(dot_unresolved_dir / "unrelated.dat") &&
            std::filesystem::is_regular_file(dot_unresolved_backup) &&
            std::filesystem::exists(dot_unresolved_meta),
        "unrelated entries stay mutable beside an unresolved rolling-back dot mount record");
  FileSystem::Umount("/utimesdot");
  std::filesystem::remove_all(dot_unresolved_dir);

#ifndef _WIN32
  const auto symlink_cwd = parent / "cwd";
  const auto symlink_alias = symlink_cwd / "alias";
  const auto symlink_real = parent / "real";
  std::filesystem::create_directories(symlink_cwd);
  std::filesystem::create_directories(symlink_real / "branch");
  std::filesystem::create_directories(symlink_real / "mounted");
  std::error_code symlink_error;
  std::filesystem::create_directory_symlink(symlink_real / "branch",
                                            symlink_alias, symlink_error);
  Check(!symlink_error, "create symlinked mount parent alias");
  const auto symlink_unresolved_dir = symlink_real / "mounted" / "unresolved";
  const auto symlink_unresolved_source = symlink_unresolved_dir / "source";
  const auto symlink_unresolved_backup = symlink_unresolved_dir / ".kyty-rename-0";
  const auto symlink_unresolved_meta =
      symlink_unresolved_dir / ".kyty-rename-0.meta";
  create_unresolved_rolling_back_fixture(
      symlink_unresolved_dir, symlink_unresolved_source);
  FileSystem::Mount(
      std::filesystem::path("cwd") / "alias" / ".." / "mounted",
      "/utimessymlink");
  const int symlink_source_fd = FileSystem::KernelOpen(
      "/utimessymlink/unresolved/source", 0x202, 0666);
  Check(symlink_source_fd == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(symlink_unresolved_source),
        "an unresolved rolling-back source blocks mutations through a symlinked mount "
        "parent");
  const int symlink_child_fd = FileSystem::KernelOpen(
      "/utimessymlink/unresolved/source/child", 0x202, 0666);
  Check(symlink_child_fd == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(symlink_unresolved_dir / "source" / "child"),
        "an unresolved rolling-back source blocks descendants through a symlinked mount "
        "parent");
  const int symlink_sibling_fd = FileSystem::KernelOpen(
      "/utimessymlink/unresolved/unrelated.dat", 0x202, 0666);
  Check(symlink_sibling_fd >= 3 &&
            FileSystem::KernelClose(symlink_sibling_fd) == OK &&
            std::filesystem::is_regular_file(symlink_unresolved_dir / "unrelated.dat") &&
            std::filesystem::is_regular_file(symlink_unresolved_backup) &&
            std::filesystem::exists(symlink_unresolved_meta),
        "unrelated entries stay mutable beside an unresolved symlinked-mount record");
  FileSystem::Umount("/utimessymlink");
  std::filesystem::remove_all(symlink_cwd);
  std::filesystem::remove_all(symlink_real);
#endif

  const auto replay_source = replay_dir / "source";
  const auto replay_destination = replay_dir / "destination.dat";
  const auto replay_backup = replay_dir / ".kyty-rename-0";
  const auto replay_meta = replay_dir / ".kyty-rename-0.meta";
  Common::File replay_source_file;
  Common::File replay_backup_file;
  Check(replay_source_file.Create(replay_source) &&
            replay_backup_file.Create(replay_backup),
        "create relative mount replay fixture files");
  uint32_t replay_written = 0;
  replay_source_file.Write("new", 3, &replay_written);
  replay_source_file.Close();
  replay_backup_file.Write("old", 3, &replay_written);
  replay_backup_file.Close();
  std::error_code replay_link_error;
  std::filesystem::create_hard_link(replay_source, replay_destination,
                                    replay_link_error);
  sys_file_identity_t replay_source_identity {};
  sys_file_identity_t replay_backup_identity {};
  const bool replay_ready =
      !replay_link_error &&
      SysFileGetEntryIdentity(replay_source, replay_source_identity) &&
      SysFileGetEntryIdentity(replay_backup, replay_backup_identity);
  const auto recorded_source = Common::ResolveRenameBindingDestination(
      std::filesystem::path("relmount") / "replay" / "source");
  Check(replay_ready && !recorded_source.empty() && recorded_source.is_absolute(),
        "resolve a relative mount source path to an absolute recovery path");
  const std::string replay_destination_name = "destination.dat";
  const std::string replay_source_string = Common::PathToString(recorded_source);
  const std::string replay_meta_contents =
      "kyty-rename-v2\nstate=installed\nsource_identity=1\nsource_device=" +
      std::to_string(replay_source_identity.device) + "\nsource_inode=" +
      std::to_string(replay_source_identity.inode) +
      "\nbackup_identity=1\nbackup_device=" +
      std::to_string(replay_backup_identity.device) + "\nbackup_inode=" +
      std::to_string(replay_backup_identity.inode) + "\ndestination_length=" +
      std::to_string(replay_destination_name.size()) + "\nsource_length=" +
      std::to_string(replay_source_string.size()) + "\n" + replay_destination_name +
      replay_source_string;
  Common::File replay_meta_file;
  Check(replay_meta_file.Create(replay_meta),
        "create relative mount replay metadata");
  replay_meta_file.Write(replay_meta_contents.data(),
                         static_cast<uint32_t>(replay_meta_contents.size()),
                         &replay_written);
  replay_meta_file.Close();
  FileSystem::Umount("/utimesrel");
  std::filesystem::current_path(original_cwd, error);
  Check(!error, "restore working directory after relative mount rename");

  FileSystem::Mount(mount_dir, "/utimesrelreplay");
  FileSystem::FileStat replay_stat {};
  Check(FileSystem::KernelStat("/utimesrelreplay/replay/destination.dat", &replay_stat) ==
                OK &&
            std::filesystem::is_regular_file(replay_destination) &&
            read_contents(replay_destination) == "new" &&
            !std::filesystem::exists(replay_backup) &&
            !std::filesystem::exists(replay_meta),
        "staged recovery with an absolute source path replays after a working-directory "
        "change");
  FileSystem::Umount("/utimesrelreplay");
  std::filesystem::remove_all(parent, error);
  Check(!error, "remove relative mount rename fixtures");
}

void TestPosixMlock() {
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto* lock = symbols.Find(
      {"mTBZfEal2Bw", "Posix", "libkernel", Loader::SymbolType::Func});
  const auto* unlock = symbols.Find(
      {"OG4RsDwLguo", "Posix", "libkernel", Loader::SymbolType::Func});
  Check(lock != nullptr && unlock != nullptr,
        "POSIX mlock and munlock exports resolve");
  const auto mlock_fn =
      reinterpret_cast<int (KYTY_SYSV_ABI *)(const void*, size_t)>(lock->vaddr);
  const auto munlock_fn =
      reinterpret_cast<int (KYTY_SYSV_ABI *)(const void*, size_t)>(unlock->vaddr);
  std::array<uint8_t, 64> buffer {};
  Check(mlock_fn(buffer.data(), buffer.size()) == 0 && mlock_fn(nullptr, 0) == 0 &&
            munlock_fn(buffer.data(), buffer.size()) == 0 && munlock_fn(nullptr, 0) == 0,
        "POSIX mlock and munlock succeed on resident guest memory");
}

void TestRandomDevices() {
  namespace Net = Libs::Network::Net;
  for (const auto* path : {"/dev/urandom", "/dev/random"}) {
    const int fd = FileSystem::KernelOpen(path, 0, 0);
    FileSystem::FileStat stat {};
    Check(fd >= 3 && FileSystem::KernelFstat(fd, &stat) == OK &&
              (stat.st_mode & 0170000) == 0020000,
          "entropy sources are character devices");
    std::array<uint8_t, 32> entropy {};
    Check(FileSystem::KernelRead(fd, entropy.data(), entropy.size()) == entropy.size(),
          "character device supplies requested entropy");
    // OpenSSL RAND_poll selects the device before reading it; a null timeout must not block.
    std::array<uint64_t, 16> readable {};
    readable[fd / 64] = uint64_t {1} << (fd % 64);
    auto writable = readable;
    const auto requested = readable;
    Check(Net::Select(fd + 1, readable.data(), writable.data(), nullptr, nullptr) == 2 &&
              readable == requested && writable == requested,
          "select reports an entropy source ready at once");
    Check(FileSystem::KernelClose(fd) == OK, "close entropy source");
    Check(Net::Select(fd + 1, readable.data(), nullptr, nullptr, nullptr) == -1 &&
              *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF,
          "select rejects a closed descriptor");
  }
}

void TestFileDescriptorFlags() {
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto* symbol = symbols.Find(
      {"8nY19bKoiZk", "Posix", "libkernel", Loader::SymbolType::Func});
  Check(symbol != nullptr, "POSIX fcntl export resolves");
  const auto fcntl = reinterpret_cast<int (KYTY_SYSV_ABI *)(int, int, int)>(symbol->vaddr);
  Check(fcntl(std::numeric_limits<int>::min(), 1, 0) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF,
        "invalid descriptor reports EBADF");
  for (const auto* path : {"/dev/urandom", "/dev/random"}) {
    const int fd = FileSystem::KernelOpen(path, 0, 0);
    Check(fd >= 3, "open descriptor for flag checks");
    Check(fcntl(fd, 1, 0) == 0 && fcntl(fd, 2, 1) == 0 && fcntl(fd, 1, 0) == 1,
          "entropy descriptor retains close-on-exec flag");
    Check(fcntl(fd, 2, 0) == 0 && fcntl(fd, 1, 0) == 0,
          "close-on-exec flag can be cleared");
    Check(fcntl(fd, -1, 0) == -1 && *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EINVAL,
          "unsupported fcntl command reports EINVAL");
    Check(FileSystem::KernelClose(fd) == OK, "close entropy source");
    Check(fcntl(fd, 1, 0) == -1 && *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF,
          "closed descriptor reports EBADF");
    const int cloexec_fd = FileSystem::KernelOpen(path, 0x00100000, 0);
    Check(cloexec_fd >= 3 && fcntl(cloexec_fd, 1, 0) == 1,
          "O_CLOEXEC sets the descriptor flag on open");
    Check(FileSystem::KernelClose(cloexec_fd) == OK, "close flagged entropy source");
  }
}

void TestSharedDescriptorTable() {
  namespace EventQueue = Libs::LibKernel::EventQueue;
  namespace Net = Libs::Network::Net;
  const int file = FileSystem::KernelOpen("/dev/urandom", 0, 0);
  EventQueue::KernelEqueue queue = EventQueue::KERNEL_EQUEUE_INVALID;
  Check(EventQueue::KernelCreateEqueue(&queue, "descriptors") == OK, "create an event queue");
  const int epoll = Net::EpollCreate("descriptors", 0);
  const int socket = Net::Socket(2, 2, 0);
  Check(static_cast<int>(static_cast<uint32_t>(queue)) == file + 1 && (queue >> 32) > 0 &&
            epoll == file + 2 && socket == file + 3,
        "files, event queues, epolls and sockets take consecutive descriptors of one table");
  Check(FileSystem::KernelClose(file) == OK && Net::Socket(2, 2, 0) == file,
        "a socket takes the lowest descriptor a file freed");
  Check(Net::SocketClose(file) == OK && EventQueue::KernelDeleteEqueue(queue) == OK &&
            Net::EpollDestroy(epoll) == 0 && Net::SocketClose(socket) == OK,
        "release the shared descriptors");
  for (int d = file; d <= socket; d++) {
    Check(FileSystem::KernelOpen("/dev/urandom", 0, 0) == d, "files reuse every released descriptor");
  }
  for (int d = file; d <= socket; d++) {
    Check(FileSystem::KernelClose(d) == OK, "close the reopened files");
  }
}

void TestSessionSignalingDescriptors() {
  Loader::SymbolDatabase symbols;
  Libs::LibNpSessionSignaling::InitNet_1_NpSessionSignaling(&symbols);
  const auto *initialize_symbol = symbols.Find(
      {"ysmw6J-P8Ak", "NpSessionSignaling", "NpSessionSignaling", Loader::SymbolType::Func});
  const auto *terminate_symbol = symbols.Find(
      {"CqJuNXo5yiM", "NpSessionSignaling", "NpSessionSignaling", Loader::SymbolType::Func});
  Check(initialize_symbol != nullptr && terminate_symbol != nullptr,
        "NpSessionSignaling initialize and terminate exports resolve");
  const auto initialize =
      reinterpret_cast<int (KYTY_SYSV_ABI *)(const void *)>(initialize_symbol->vaddr);
  const auto terminate = reinterpret_cast<int (KYTY_SYSV_ABI *)()>(terminate_symbol->vaddr);
  constexpr int NotInitialized = static_cast<int>(0x80553301u);
  constexpr int AlreadyInitialized = static_cast<int>(0x80553302u);
  const int file = FileSystem::KernelOpen("/dev/urandom", 0, 0);
  Check(FileSystem::KernelClose(file) == OK, "find the lowest free descriptor");
  struct InitParam {
    int http2_context = 0;
    size_t pool_size = 0x80000;
    uint64_t cpu_affinity_mask = 0;
    int32_t thread_priority = 700;
    size_t thread_stack_size = 0x8000;
  } param;
  Check(initialize(&param) == OK && initialize(&param) == AlreadyInitialized,
        "NpSessionSignaling initializes once");
  const int after_initialize = FileSystem::KernelOpen("/dev/urandom", 0, 0);
  Check(after_initialize == file + 3 && FileSystem::KernelClose(after_initialize) == OK,
        "the initialized library holds three descriptors");
  Check(terminate() == OK && terminate() == NotInitialized, "NpSessionSignaling terminates once");
  const int after_terminate = FileSystem::KernelOpen("/dev/urandom", 0, 0);
  Check(after_terminate == file && FileSystem::KernelClose(after_terminate) == OK,
        "terminate releases the library's descriptors");
}

void TestAudioPropagationSourceDestroyExport() {
  Loader::SymbolDatabase symbols;
  Libs::LibAudioPropagation::InitAudio_1_AudioPropagation(&symbols);
  const auto* symbol = symbols.Find(
      {"wkseM3LWPuc", "AudioPropagation", "AudioPropagation", Loader::SymbolType::Func});
  Check(symbol != nullptr, "AudioPropagation source destroy export resolves");
  const auto destroy =
      reinterpret_cast<int32_t (KYTY_SYSV_ABI *)(uint64_t)>(symbol->vaddr);
  Check(destroy(1) == 0, "AudioPropagation source destroy accepts a source handle");
}

void TestSysmoduleReferences() {
  Loader::SymbolDatabase symbols;
  Libs::InitSysmodule_1(&symbols);
  using ModuleCall = int (KYTY_SYSV_ABI *)(uint16_t);
  const auto resolve = [&](const char* nid) {
    const auto* symbol = symbols.Find(
        {nid, "Sysmodule", "Sysmodule", Loader::SymbolType::Func});
    Check(symbol != nullptr, "Sysmodule export resolves");
    return reinterpret_cast<ModuleCall>(symbol->vaddr);
  };
  const auto load = resolve("g8cM39EUZ6o");
  const auto unload = resolve("eR2bZFAAU0Q");
  const auto is_loaded = resolve("fMP5NHUOaMk");
  constexpr int unloaded = static_cast<int>(0x805a1001u);
  Check(load(0x115) == Libs::LibKernel::KERNEL_ERROR_ENOENT && is_loaded(0x115) == unloaded &&
            unload(0x115) == unloaded,
        "missing packaged NpCppWebApi fails without recording a loaded module");
  Check(load(0x113) == OK && is_loaded(0xb4) == unloaded,
        "loading entitlement access does not mark AppContent loaded");
  Check(unload(0x113) == OK, "release independent module reference");
  for (const uint16_t id : {0x113, 0xb4}) {
    Check(is_loaded(id) == unloaded, "unloaded module allows guest initialization");
    Check(unload(id) == unloaded, "unloading an absent module reports UNLOADED");
    Check(load(id) == OK && load(id) == OK && is_loaded(id) == OK,
          "repeated loads retain references");
    Check(unload(id) == OK && is_loaded(id) == OK,
          "one unload preserves the remaining reference");
    Check(unload(id) == OK && is_loaded(id) == unloaded,
          "last unload restores unloaded status");
  }
  const auto* internal_symbol = symbols.Find(
      {"hHrGoGoNf+s", "Sysmodule", "Sysmodule", Loader::SymbolType::Func});
  Check(internal_symbol != nullptr, "internal Sysmodule load export resolves");
  const auto internal_load =
      reinterpret_cast<int (KYTY_SYSV_ABI *)(uint16_t, int, int, int, int*)>(
          internal_symbol->vaddr);
  int result = -1;
  Check(internal_load(0x115, 0, 0, 0, &result) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            result == Libs::LibKernel::KERNEL_ERROR_ENOENT && is_loaded(0x115) == unloaded,
        "internal module loading propagates missing native module failure");
  Check(internal_load(0xb4, 0, 0, 0, &result) == OK && result == OK &&
            is_loaded(0xb4) == OK && unload(0xb4) == OK && is_loaded(0xb4) == unloaded,
        "internal and public module operations share load state");
}

void TestSystemServiceEntitlementEvents() {
  Loader::SymbolDatabase symbols;
  Libs::InitSystemService_1(&symbols);
  Libs::InitAppContent_1(&symbols);
  const auto resolve = [&](const char* nid, const char* library, const char* module) {
    const auto* symbol = symbols.Find(
        {nid, library, module, Loader::SymbolType::Func});
    Check(symbol != nullptr, "entitlement event export resolves");
    return symbol->vaddr;
  };
  const auto initialize = reinterpret_cast<int (KYTY_SYSV_ABI *)(const void*, void*)>(
      resolve("R9lA82OraNs", "AppContent", "AppContentUtil"));
  struct Status {
    int32_t event_num;
    bool overlay, background, vr;
    uint8_t reserved[127];
  };
  struct Event {
    int32_t type;
    uint8_t data[8192];
  };
  static_assert(sizeof(Status) == 136 && sizeof(Event) == 8196);
  const auto get_status = reinterpret_cast<int (KYTY_SYSV_ABI *)(Status*)>(
      resolve("rPo6tV8D9bM", "SystemService", "SystemService"));
  const auto receive = reinterpret_cast<int (KYTY_SYSV_ABI *)(Event*)>(
      resolve("656LMQSrg6U", "SystemService", "SystemService"));
  Status status {};
  Event event {};
  Check(get_status(&status) == OK && status.event_num == 0,
        "SystemService starts without pending events");
  std::array<uint8_t, 32> init {};
  std::array<uint8_t, 40> boot {};
  Check(initialize(init.data(), boot.data()) == OK,
        "AppContent initialization generates an entitlement notification");
  Check(get_status(&status) == OK && status.event_num == 1 &&
            get_status(&status) == OK && status.event_num == 1,
        "status queries preserve pending notifications");
  Check(receive(nullptr) == Libs::SystemService::SYSTEM_SERVICE_ERROR_PARAMETER &&
            get_status(&status) == OK && status.event_num == 1,
        "invalid event output does not consume a notification");
  std::memset(&event, 0xff, sizeof(event));
  Check(receive(&event) == OK && event.type == 0x10000003 &&
            std::all_of(std::begin(event.data), std::end(event.data),
                        [](uint8_t byte) { return byte == 0; }) &&
            get_status(&status) == OK && status.event_num == 0,
        "receive delivers the entitlement event with cleared payload exactly once");
  Check(receive(&event) == Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT,
        "empty event queue reports NO_EVENT");
}

void TestAddContent(const std::filesystem::path& root) {
  const auto folder = root / "add-ons";
  const auto write = [](const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    Common::File file;
    Check(file.Create(path), "create add-on fixture");
    uint32_t written = 0;
    file.Write(text.data(), static_cast<uint32_t>(text.size()), &written);
    Check(written == text.size(), "write add-on fixture");
  };
  const auto label = [](unsigned index) {
    std::array<char, 17> value {};
    std::snprintf(value.data(), value.size(), "DLC%013u", index);
    return std::string(value.data());
  };
  const auto param = [](const std::string& title, const std::string& entitlement) {
    return "{\"contentId\":\"UP0001-" + title + "_00-" + entitlement + "\"}";
  };
  write(folder / "foreign" / "sce_sys" / "param.json", param("PPSA22222", label(0)));
  write(folder / "foreign-label" / "sce_sys" / "param.json",
        param("PPSA22222", "PPSA11111XXXXXXX"));
  write(folder / "outside" / "param.json", param("PPSA11111", label(66)));
  write(folder / "invalid" / "sce_sys" / "param.json", "{\"contentId\":17}");
  write(folder / "malformed" / "sce_sys" / "param.json", "{broken");
  write(folder / "short-id" / "sce_sys" / "param.json", param("PPSA11111", "SHORT"));
  write(folder / "base-game" / "sce_sys" / "param.json",
        "{\"contentId\":\"UP0001-PPSA11111_00-BASE000000000000\",\"applicationCategoryType\":0}");
  for (unsigned i = 0; i < 65; ++i) {
    write(folder / label(i) / "sce_sys" / "param.json", param("PPSA11111", label(i)));
  }
  write(folder / "duplicate" / "sce_sys" / "param.json", param("PPSA11111", label(1)));
  write(folder / label(0) / "payload.txt", "DLC payload");

  Loader::AddContentLoad(folder, {}, "");
  Check(Loader::AddContentGetAll().empty(), "unknown title never exposes unrelated add-ons");
  Loader::AddContentLoad(folder, {}, "PPSA11111");
  Check(Loader::AddContentGetAll().size() == 65,
        "scan filters title before deduplication and ignores invalid/non-package metadata");

  struct Label { char data[17]; char padding[3]; };
  struct Info { Label label; uint32_t package_type; uint32_t download_status; };
  struct MountPoint { char data[16]; };
  static_assert(sizeof(Label) == 20 && sizeof(Info) == 28 && sizeof(MountPoint) == 16);
  Loader::SymbolDatabase symbols;
  Libs::InitAppContent_1(&symbols);
  Libs::LibNpEntitlementAccess::InitNet_1_NpEntitlementAccess(&symbols);
  const auto resolve = [&](const char* nid) {
    const auto* symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "add-on export resolves");
    return symbol->vaddr;
  };
  const auto initialize = reinterpret_cast<int (KYTY_SYSV_ABI *)(const void*, void*)>(
      resolve("jO8DM8oyego"));
  const auto list = reinterpret_cast<int (KYTY_SYSV_ABI *)(uint32_t, Info*, uint32_t, uint32_t*)>(
      resolve("TFyU+KFBv54"));
  const auto get = reinterpret_cast<int (KYTY_SYSV_ABI *)(uint32_t, const Label*, Info*)>(
      resolve("xddD23+8TfQ"));
  const auto mount = reinterpret_cast<int (KYTY_SYSV_ABI *)(uint32_t, const Label*, MountPoint*)>(
      resolve("VANhIWcqYak"));
  const auto unmount = reinterpret_cast<int (KYTY_SYSV_ABI *)(const MountPoint*)>(
      resolve("3rHWaV-1KC4"));
  std::array<char, 32> init {}, boot {};
  Check(initialize(init.data(), boot.data()) == OK, "initialize add-on entitlements");
  uint32_t count = 0;
  Check(list(0, nullptr, 0, &count) == OK && count == 68,
        "query existing and detected add-ons together");
  Check(list(0, nullptr, 1, &count) == OK && count == 68,
        "count-only query ignores output capacity");
  Check(list(1, nullptr, 0, &count) == OK && count == 68,
        "existing service-label handling remains unchanged");
  std::array<Info, 5> info {};
  info[4].package_type = 99;
  Check(list(0, info.data(), 4, &count) == OK && count == 68 && info[4].package_type == 99,
        "truncated entitlement list reports total and respects output capacity");
  constexpr std::array<const char*, 3> existing {"85y-je", "5d5c48", "_mtqu6"};
  Info single {};
  for (size_t i = 0; i < existing.size(); ++i) {
    Check(std::strcmp(info[i].label.data, existing[i]) == 0 &&
              info[i].package_type == 3 && info[i].download_status == 4 &&
              get(1, &info[i].label, &single) == OK &&
              std::memcmp(&single, &info[i], sizeof(single)) == 0,
          "existing entitlements retain their order, metadata, and individual lookups");
  }
  Check(std::strcmp(info[3].label.data, label(0).c_str()) == 0 &&
            info[3].package_type == 2 && info[3].download_status == 4 &&
            get(0, &info[3].label, &single) == OK &&
            std::memcmp(&single, &info[3], sizeof(single)) == 0,
        "detected add-ons follow existing entitlements with matching individual lookups");
  Label missing {};
  std::memcpy(missing.data, "MISSING000000000", 16);
  MountPoint point {};
  Check(get(0, &missing, &single) == static_cast<int>(0x817d0007u) &&
            mount(0, &missing, &point) == static_cast<int>(0x80d90005u),
        "unknown add-on returns entitlement and mount errors");
  Check(mount(0, nullptr, &point) == static_cast<int>(0x80d90002u) &&
            list(0, nullptr, 0, nullptr) == static_cast<int>(0x817d0002u),
        "null add-on parameters return parameter errors");
  Check(mount(0, &info[3].label, &point) == OK &&
            !std::string_view(point.data).ends_with('/'),
        "mount owned add-on without trailing slash");
  MountPoint repeated {};
  Check(mount(0, &info[3].label, &repeated) == static_cast<int>(0x80d90003u),
        "duplicate mount reports BUSY");
  const std::string mounted_file = std::string(point.data) + "/payload.txt";
  const int fd = FileSystem::KernelOpen(mounted_file.c_str(), 0, 0);
  std::array<char, 11> payload {};
  Check(fd >= 3 && FileSystem::KernelRead(fd, payload.data(), payload.size()) == payload.size() &&
            std::string_view(payload.data(), payload.size()) == "DLC payload" &&
            FileSystem::KernelClose(fd) == OK,
        "guest reads the original mount after a rejected duplicate mount");
  Check(unmount(&point) == OK && FileSystem::GetRealFilename(mounted_file).empty() &&
            unmount(&point) == static_cast<int>(0x80d90004u),
        "unmount removes mapping and repeated unmount reports NOT_MOUNTED");
  std::array<MountPoint, 64> mounts {};
  for (unsigned i = 0; i < mounts.size(); ++i) {
    Label entitlement {};
    std::memcpy(entitlement.data, label(i).c_str(), 17);
    Check(mount(0, &entitlement, &mounts[i]) == OK, "mount up to the simultaneous mount limit");
  }
  Label extra {};
  std::memcpy(extra.data, label(64).c_str(), 17);
  Check(mount(0, &extra, &point) == static_cast<int>(0x80d90006u),
        "65th simultaneous mount returns MOUNT_FULL");
  Check(unmount(&mounts[0]) == OK && mount(0, &extra, &point) == OK,
        "freed mount slot can be reused");
  Check(unmount(&point) == OK, "unmount reused slot");
  for (size_t i = 1; i < mounts.size(); ++i) {
    Check(unmount(&mounts[i]) == OK, "unmount fixture");
  }

  const auto user_dir = root / "user-add-on";
  write(user_dir / "payload.txt", "user payload");
  const auto user_arg = label(0) + "=" + Common::PathToString(user_dir);
  Check(!Common::ParseAddContent("SHORT") && !Common::ParseAddContent("lowercase0000000") &&
            !Common::ParseAddContent("LICENSE0000000001") &&
            !Common::ParseAddContent(user_arg + "/missing"),
        "user add-on needs a 16-character A-Z/0-9 label and an existing folder");
  const auto licensed = Common::ParseAddContent("LICENSE000000001");
  const auto replaced = Common::ParseAddContent(user_arg);
  const auto duplicate =
      Common::ParseAddContent("LICENSE000000001=" + Common::PathToString(user_dir));
  Check(licensed && replaced && duplicate, "user add-ons parse with and without extra data");
  Loader::AddContentLoad(folder, {*duplicate, *licensed, *replaced}, "PPSA11111");
  Check(list(0, nullptr, 0, &count) == OK && count == 69,
        "user add-ons replace detected labels and append new ones");
  Label user {};
  std::memcpy(user.data, "LICENSE000000001", 17);
  Check(get(0, &user, &single) == OK && single.package_type == 3 && single.download_status == 0 &&
            mount(0, &user, &point) == static_cast<int>(0x80d90005u),
        "last entry of a label wins and a license-only add-on has no extra data to mount");
  Check(mount(0, &info[3].label, &point) == OK, "user add-on mounts its extra data");
  const std::string user_file = std::string(point.data) + "/payload.txt";
  const int user_fd = FileSystem::KernelOpen(user_file.c_str(), 0, 0);
  std::array<char, 12> user_payload {};
  Check(user_fd >= 3 &&
            FileSystem::KernelRead(user_fd, user_payload.data(), user_payload.size()) ==
                user_payload.size() &&
            std::string_view(user_payload.data(), user_payload.size()) == "user payload" &&
            FileSystem::KernelClose(user_fd) == OK && unmount(&point) == OK,
        "user add-on replaces the detected folder of its label");

  Loader::AddContentLoad(folder / "missing", {}, "PPSA11111");
  Check(list(0, info.data(), 4, &count) == OK && count == 3,
        "missing add-ons folder retains existing entitlements");
  for (size_t i = 0; i < existing.size(); ++i) {
    Check(std::strcmp(info[i].label.data, existing[i]) == 0 &&
              get(0, &info[i].label, &single) == OK,
          "existing entitlement lookup works without detected add-ons");
  }
}

void TestSaveOpenVisibility() {
  constexpr char Path[] = "/savedata0/visible-save.dat";
  constexpr char Payload[] = "saved progress";

  const int fd = FileSystem::KernelOpen(Path, 0xa01, 0777);
  Check(fd >= 3, "create save file exclusively");
  FileSystem::FileStat stat {};
  Check(FileSystem::KernelStat(Path, &stat) == OK && stat.st_size == 0,
        "created save file is visible before close");
  Check(FileSystem::KernelOpen(Path, 0xa01, 0777) ==
            Libs::LibKernel::KERNEL_ERROR_EEXIST,
        "exclusive creation detects an open save file");
  Check(FileSystem::KernelWrite(fd, Payload, sizeof(Payload) - 1) ==
            sizeof(Payload) - 1,
        "populate save file before truncation");
  Check(FileSystem::KernelClose(fd) == OK, "close populated save file");
  Check(FileSystem::KernelStat(Path, &stat) == OK &&
            stat.st_size == sizeof(Payload) - 1,
        "save file contains the truncation fixture");

  const int truncated = FileSystem::KernelOpen(Path, 0x401, 0777);
  Check(truncated >= 3, "truncate existing save file");
  Check(FileSystem::KernelStat(Path, &stat) == OK && stat.st_size == 0,
        "save truncation is visible before close");
  Check(FileSystem::KernelClose(truncated) == OK, "close truncated save file");
  Check(FileSystem::KernelUnlink("/savedata0") == Libs::LibKernel::KERNEL_ERROR_EPERM,
        "unlink refuses a directory");
  Check(FileSystem::KernelMkdir(Path, 0777) == Libs::LibKernel::KERNEL_ERROR_EEXIST &&
            FileSystem::KernelMkdir("/savedata0", 0777) == Libs::LibKernel::KERNEL_ERROR_EEXIST,
        "mkdir reports an existing file or directory");
}

bool HasTestWriteTime(const FileSystem::FileStat &stat) {
  return stat.st_mtim.tv_sec == 1700000000 && stat.st_mtim.tv_nsec == 123456700 &&
         stat.st_birthtim.tv_sec == 1700000000 && stat.st_birthtim.tv_nsec == 123456700 &&
         stat.st_atim.tv_sec > 1700000000;
}

void TestStatTimes() {
  constexpr char Path[] = "/savedata0/stat-times.dat";
  const int fd = FileSystem::KernelOpen(Path, 0x602, 0777);
  Check(fd >= 3, "create stat time fixture");
  SetUnixWriteTime(FileSystem::GetRealFilename(Path), 1700000000123456700);
  FileSystem::FileStat by_path {};
  FileSystem::FileStat by_fd {};
  Check(FileSystem::KernelStat(Path, &by_path) == OK && FileSystem::KernelFstat(fd, &by_fd) == OK &&
            HasTestWriteTime(by_path) && HasTestWriteTime(by_fd),
        "stat and fstat report exact host file times");
  Check(FileSystem::KernelClose(fd) == OK, "close stat time fixture");
}

void TestUtimes() {
  namespace Kernel = Libs::LibKernel;
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto* symbol = symbols.Find(
      {"0Cq8ipKr9n0", "libkernel", "libkernel", Loader::SymbolType::Func});
  Check(symbol != nullptr, "sceKernelUtimes export resolves");
  const auto utimes = reinterpret_cast<int (KYTY_SYSV_ABI *)(
      const char*, const Kernel::KernelTimeval *)>(symbol->vaddr);

  // nullopt distinguishes a failed scan from a successful scan with no artifact: callers
  // compare against false so an unreadable directory cannot make an assertion pass.
  const auto has_rename_recovery_artifact = [](const std::filesystem::path& directory) {
    std::optional<bool> result  = false;
    std::error_code     error;
    for (std::filesystem::directory_iterator entry(directory, error), end;
         !error && entry != end; entry.increment(error)) {
      if (Common::IsRenameRecoveryName(Common::PathToString(entry->path().filename()))) {
        result = true;
        break;
      }
    }
    if (error) {
      return std::optional<bool> {};
    }
    return result;
  };

  constexpr char Path[] = "/savedata0/utimes-save.dat";
  const int fd = FileSystem::KernelOpen(Path, 0x602, 0777);
  Check(fd >= 3 && FileSystem::KernelClose(fd) == OK, "create utimes fixture");

  const Kernel::KernelTimeval times[2] {{1600000000, 0}, {1700000000, 0}};
  FileSystem::FileStat stat {};
  Check(utimes(Path, times) == OK && FileSystem::KernelStat(Path, &stat) == OK &&
            stat.st_atim.tv_sec == 1600000000 &&
            stat.st_mtim.tv_sec == 1700000000,
        "sceKernelUtimes sets access and modification times");

  // A null times pointer must store the current time, in both fields, not an old value.
  const auto now_seconds = [] {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  };
  const auto update_current = [&](const char* path, const char* text) {
    const auto before = now_seconds();
    Check(utimes(path, nullptr) == OK && FileSystem::KernelStat(path, &stat) == OK, text);
    const auto after = now_seconds();
    // Coarse filesystems may round down; allow two seconds on either side.
    Check(stat.st_atim.tv_sec >= before - 2 && stat.st_atim.tv_sec <= after + 2 &&
              stat.st_mtim.tv_sec >= before - 2 && stat.st_mtim.tv_sec <= after + 2,
          text);
  };

  const Kernel::KernelTimeval precise[2] {{1600000000, 123456}, {1700000000, 654321}};
  Check(utimes(Path, precise) == OK && FileSystem::KernelStat(Path, &stat) == OK &&
            stat.st_atim.tv_sec == 1600000000 && stat.st_atim.tv_nsec == 123456000 &&
            stat.st_mtim.tv_sec == 1700000000 && stat.st_mtim.tv_nsec == 654321000,
        "sceKernelUtimes preserves microseconds");

  auto mount_root = FileSystem::GetRealFilename("/savedata0");
  if (mount_root.filename().empty()) {
    mount_root = mount_root.parent_path();
  }
  const auto outside = mount_root.parent_path() / (mount_root.filename().string() + "-utimes-outside.dat");
  Common::File outside_file;
  Check(outside_file.Create(outside), "create outside utimes fixture");
  outside_file.Close();
  SetUnixWriteTime(outside, 1600000000000000000);
  const auto outside_before = Common::File::GetTimes(outside);
  const std::string escaped = "/savedata0/../" + outside.filename().string();
  const auto outside_after_check = utimes(escaped.c_str(), times);
  const auto outside_after = Common::File::GetTimes(outside);
  Check(outside_after_check == Kernel::KERNEL_ERROR_ENOENT && outside_before && outside_after &&
            outside_before->access_ns == outside_after->access_ns &&
            outside_before->write_ns == outside_after->write_ns,
        "sceKernelUtimes rejects traversal outside the guest namespace");
  Check(utimes("/savedata0/utimes-save.dat/.", times) == Kernel::KERNEL_ERROR_ENOENT,
        "sceKernelUtimes rejects a terminal dot on a regular file");
  const auto parse_recovery_with_claim = [](const std::string& claim_line) {
    const std::string metadata = "kyty-rename-v2\nstate=staged\n" + claim_line +
                                 "destination_length=1\nsource_length=1\nds";
    return Common::ParseRenameRecoveryMetadata(metadata);
  };
  const auto legacy_recovery_record = parse_recovery_with_claim("");
  const auto valid_claim_record =
      parse_recovery_with_claim("backup_claim=.kyty-rename-0.meta.tmp-retire-0\n");
  Check(legacy_recovery_record && legacy_recovery_record->backup_claim_path.empty() &&
            valid_claim_record &&
            Common::PathToString(valid_claim_record->backup_claim_path) ==
                ".kyty-rename-0.meta.tmp-retire-0" &&
            !parse_recovery_with_claim("backup_claim=\n") &&
            !parse_recovery_with_claim("backup_claim=.\n") &&
            !parse_recovery_with_claim("backup_claim=..\n") &&
            !parse_recovery_with_claim("backup_claim=../escape\n") &&
            !parse_recovery_with_claim("backup_claim=dir/file\n") &&
            !parse_recovery_with_claim("backup_claim=dir\\file\n") &&
            !parse_recovery_with_claim("backup_claim=.kyty-rename-0\n") &&
            !parse_recovery_with_claim("backup_claim=other.meta.tmp-0\n")
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
            && !parse_recovery_with_claim(
                "backup_claim=.kyty-rename-0:alt.meta.tmp-retire-0\n")
#endif
        ,
        "rename recovery metadata parses legacy and valid backup claims and rejects unsafe "
        "claim names");
  Check(Common::IsRenameNoReplaceTempName(
            ".kyty-rename-noreplace-0123456789abcdef0123456789abcdef.meta.tmp-fallback") &&
            !Common::IsRenameNoReplaceTempName(
                ".kyty-rename-0.meta.tmp-fallback") &&
            !Common::IsRenameNoReplaceTempName(
                ".kyty-rename-noreplace-short.meta.tmp-fallback") &&
            !Common::IsRenameNoReplaceTempName(
                ".kyty-rename-noreplace-0123456789abcdef0123456789abcdeg.meta.tmp-fallback") &&
            !Common::IsRenameNoReplaceTempName(
                ".kyty-rename-noreplace-0123456789abcdef0123456789abcdef.meta"),
        "only the fixed-width hex no-replace fallback temp name is recognized for "
        "recovery");
  const std::string binding_temp_name =
      ".kyty-rename-noreplace-0123456789abcdef0123456789abcdef.meta.tmp-fallback";
  const std::string binding_file_name = binding_temp_name + ".dest";
  Check(!Common::IsRenameNoReplaceTempName(binding_file_name) &&
            Common::IsRenameNoReplaceTempBindingName(binding_file_name) &&
            !Common::IsRenameNoReplaceTempBindingName(binding_temp_name) &&
            !Common::IsRenameNoReplaceTempBindingName(".kyty-rename-0.meta.tmp-fallback.dest") &&
            !Common::IsRenameNoReplaceTempBindingName(
                ".kyty-rename-noreplace-short.meta.tmp-fallback.dest") &&
            Common::IsRenameTempName(binding_file_name) &&
            Common::PathToString(Common::RenameNoReplaceTempBindingPath(binding_temp_name)) ==
                binding_file_name,
        "the destination binding sidecar is recognized as a hidden non-temp recovery name");
  const auto parse_dir_identity = [](const std::string& dir_lines) {
    const std::string metadata =
        "kyty-rename-v2\nstate=staged\nsource_identity=1\nsource_device=10\n"
        "source_inode=11\nbackup_identity=1\nbackup_device=12\nbackup_inode=13\n" +
        dir_lines + "destination_length=1\nsource_length=1\nds";
    return Common::ParseRenameRecoveryMetadata(metadata);
  };
  const auto legacy_dir_identity_record = parse_dir_identity("");
  const auto valid_dir_identity_record =
      parse_dir_identity("dir_identity=1\ndir_device=14\ndir_inode=15\n");
  const auto native_binding_root_path = mount_root.lexically_normal();
  const auto native_binding_root = Common::PathToString(native_binding_root_path);
  const auto native_binding_separator =
      static_cast<char>(std::filesystem::path::preferred_separator);
  const auto valid_native_binding = Common::PathToString(
      (native_binding_root_path / "dir" / "file").lexically_normal());
  const auto non_normalized_native_binding =
      Common::PathToString(native_binding_root_path / "dir" / ".." / "file");
  const std::string nul_native_binding =
      native_binding_root + native_binding_separator + std::string("file\0extra", 10);
  const std::string too_long_native_binding =
      native_binding_root + native_binding_separator +
      std::string(Common::kRenameNoReplaceTempBindingMaxSize, 'a');
  Check(legacy_dir_identity_record && !legacy_dir_identity_record->dir_identity_known &&
            legacy_dir_identity_record->dir_identity.device == 0 &&
            legacy_dir_identity_record->dir_identity.inode == 0 &&
            valid_dir_identity_record && valid_dir_identity_record->dir_identity_known &&
            valid_dir_identity_record->dir_identity.device == 14 &&
            valid_dir_identity_record->dir_identity.inode == 15 &&
            !parse_dir_identity("dir_identity=1\n") &&
            !parse_dir_identity("dir_identity=1\ndir_device=14\n") &&
            !parse_dir_identity("dir_identity=1\ndir_inode=15\n") &&
            !parse_dir_identity("dir_device=14\ndir_inode=15\n") &&
            !parse_dir_identity("dir_identity=2\ndir_device=14\ndir_inode=15\n") &&
            !parse_dir_identity("dir_identity=1\ndir_device=x\ndir_inode=15\n") &&
            Common::IsValidRenameNoReplaceTempBindingDestination(valid_native_binding) &&
            !Common::IsValidRenameNoReplaceTempBindingDestination("") &&
            !Common::IsValidRenameNoReplaceTempBindingDestination("relative/file") &&
            !Common::IsValidRenameNoReplaceTempBindingDestination(
                non_normalized_native_binding) &&
            !Common::IsValidRenameNoReplaceTempBindingDestination(nul_native_binding) &&
            !Common::IsValidRenameNoReplaceTempBindingDestination(too_long_native_binding),
        "optional metadata directory identity parses as a complete group and legacy records "
        "remain valid");
  const auto parse_invalid_utf8_metadata = [](const std::string& destination,
                                               const std::string& source,
                                               const std::string& claim) {
    std::string metadata = "kyty-rename-v2\nstate=staged\n";
    if (!claim.empty()) {
      metadata += "backup_claim=" + claim + "\n";
    }
    metadata += "destination_length=" + std::to_string(destination.size()) +
                "\nsource_length=" + std::to_string(source.size()) + "\n" +
                destination + source;
    return Common::ParseRenameRecoveryMetadata(metadata);
  };
  const std::string invalid_utf8_destination =
      std::string("d") + static_cast<char>(0xFF);
  const std::string invalid_utf8_source = std::string("s") + static_cast<char>(0xFF);
  const std::string invalid_utf8_claim =
      std::string(".kyty-rename-0.meta.tmp-") + static_cast<char>(0xFF);
  const std::string invalid_utf8_binding =
      std::string("/tmp/") + static_cast<char>(0xFF);
  const std::string invalid_utf8_pointer =
      std::string(Common::kRenamePointerMagic) + "1\n/tmp/" + static_cast<char>(0xFF);
  const std::string overlong_utf8 = std::string("/tmp/") + static_cast<char>(0xC0) +
                                    static_cast<char>(0xAF);
  Check(!parse_invalid_utf8_metadata(invalid_utf8_destination, "s", "") &&
            !parse_invalid_utf8_metadata("d", invalid_utf8_source, "") &&
            !parse_invalid_utf8_metadata("d", "s", invalid_utf8_claim) &&
            !Common::ParseRenamePointer(invalid_utf8_pointer) &&
            !Common::IsValidRenameNoReplaceTempBindingDestination(invalid_utf8_binding) &&
            !Common::IsValidRenameNoReplaceTempBindingDestination(overlong_utf8) &&
            Common::ParseRenamePointer(
                std::string(Common::kRenamePointerMagic) + "1\n/tmp/valid.meta"),
        "recovery parsing rejects invalid UTF-8 before converting paths to filesystem paths");
  const std::string nul_destination = std::string("d") + '\0' + "x";
  const std::string nul_source = std::string("s") + '\0' + "x";
  const std::string nul_claim = std::string(".kyty-rename-0.meta.tmp-") + '\0' + "0";
  const std::string nul_pointer =
      std::string(Common::kRenamePointerMagic) + "1\n/tmp/valid" + '\0' + ".meta";
  Check(!parse_invalid_utf8_metadata(nul_destination, "s", "") &&
            !parse_invalid_utf8_metadata("d", nul_source, "") &&
            !parse_invalid_utf8_metadata("d", "s", nul_claim) &&
            !Common::ParseRenamePointer(nul_pointer),
        "recovery parsing rejects NUL bytes in destination, source, claim and pointer paths");
  const auto parse_destination_name = [](const std::string& destination) {
    const std::string metadata = "kyty-rename-v2\nstate=staged\ndestination_length=" +
                                 std::to_string(destination.size()) +
                                 "\nsource_length=1\n" + destination + "s";
    return Common::ParseRenameRecoveryMetadata(metadata);
  };
  const auto single_component_destination = parse_destination_name("restored.dat");
  Check(single_component_destination &&
            Common::PathToString(single_component_destination->destination_name) ==
                "restored.dat"
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
            && !parse_destination_name("c:restored.dat")
#endif
        ,
        "recovery destination names must be a single filename component");
  {
    std::error_code relative_ec;
    const auto      relative_cwd = std::filesystem::current_path(relative_ec);
    const auto      normalized =
        Common::ResolveRenameBindingDestination(std::filesystem::path("./dst"));
    Check(!relative_ec && !normalized.empty() && normalized.is_absolute() &&
              Common::IsValidRenameNoReplaceTempBindingDestination(
                  Common::PathToString(normalized)) &&
              normalized.filename() == "dst" &&
              Common::PathToString(normalized) ==
                  Common::PathToString(
                      std::filesystem::weakly_canonical(relative_cwd, relative_ec) / "dst"),
          "relative binding destination is normalized to a valid absolute path");
  }

#ifndef _WIN32
  const auto outside_link = mount_root / "utimes-outside-link";
  std::error_code link_error;
  std::filesystem::create_symlink(outside, outside_link, link_error);
  Check(!link_error && std::filesystem::is_symlink(outside_link),
        "create outside symlink fixture");
  if (!link_error) {
    const auto outside_before_link = Common::File::GetTimes(outside);
    const auto link_check = utimes("/savedata0/utimes-outside-link", times);
    const auto outside_after_link = Common::File::GetTimes(outside);
    Check(link_check == Kernel::KERNEL_ERROR_ENOENT && outside_before_link && outside_after_link &&
              outside_before_link->access_ns == outside_after_link->access_ns &&
              outside_before_link->write_ns == outside_after_link->write_ns,
          "sceKernelUtimes rejects symlinks escaping the mount");
    std::filesystem::remove(outside_link, link_error);
  }
  const auto archive_link = mount_root / "utimes-link.zar!";
  std::filesystem::create_directory_symlink(mount_root.parent_path(), archive_link, link_error);
  if (!link_error) {
    const std::string archive_escape =
        "/savedata0/utimes-link.zar!/" + outside.filename().string();
    const auto archive_before = Common::File::GetTimes(outside);
    const auto archive_check = utimes(archive_escape.c_str(), times);
    const auto archive_after = Common::File::GetTimes(outside);
    Check(archive_check == Kernel::KERNEL_ERROR_ENOENT && archive_before && archive_after &&
              archive_before->access_ns == archive_after->access_ns &&
              archive_before->write_ns == archive_after->write_ns,
          "sceKernelUtimes rejects archive-spelled symlinks escaping the mount");
    std::filesystem::remove(archive_link, link_error);
  }
  const auto backslash_sibling =
      mount_root.parent_path() / (mount_root.filename().string() + "\\other");
  std::filesystem::create_directories(backslash_sibling);
  Common::File backslash_target;
  Check(backslash_target.Create(backslash_sibling / "target"),
        "create backslash sibling fixture");
  backslash_target.Close();
  const auto backslash_link = mount_root / "utimes-backslash-link";
  std::filesystem::create_directory_symlink(backslash_sibling, backslash_link, link_error);
  if (!link_error) {
    Check(utimes("/savedata0/utimes-backslash-link/target", times) ==
              Kernel::KERNEL_ERROR_ENOENT,
          "sceKernelUtimes compares canonical paths by path components");
    std::filesystem::remove(backslash_link, link_error);
  }
  std::filesystem::remove_all(backslash_sibling, link_error);
  const auto inside_link = mount_root / "utimes-inside-link";
  std::filesystem::create_symlink(mount_root / "utimes-save.dat", inside_link, link_error);
  if (!link_error) {
    const Kernel::KernelTimeval link_times[2] {{1610000000, 111111}, {1710000000, 222222}};
    Check(utimes("/savedata0/utimes-inside-link", link_times) == OK &&
              FileSystem::KernelStat(Path, &stat) == OK &&
              stat.st_atim.tv_sec == 1610000000 && stat.st_atim.tv_nsec == 111111000 &&
              stat.st_mtim.tv_sec == 1710000000 && stat.st_mtim.tv_nsec == 222222000,
          "sceKernelUtimes follows symlinks inside the mount");
    Check(utimes(Path, precise) == OK && FileSystem::KernelStat(Path, &stat) == OK &&
              stat.st_atim.tv_sec == 1600000000 && stat.st_atim.tv_nsec == 123456000 &&
              stat.st_mtim.tv_sec == 1700000000 && stat.st_mtim.tv_nsec == 654321000,
          "restore utimes fixture timestamps after symlink update");
    std::filesystem::remove(inside_link, link_error);
  }
  const auto link_target_root = mount_root / "utimes-link-target";
  const auto link_target_dir = link_target_root / "dir";
  std::filesystem::create_directories(link_target_dir);
  std::filesystem::create_directories(link_target_root / "temp");
  Common::File link_victim;
  Check(link_victim.Create(link_target_root / "victim") &&
            FileSystem::GetRealFilename("/savedata0/utimes-link-target/victim") ==
                link_target_root / "victim",
        "create symlink parent traversal victim fixture");
  link_victim.Close();
  const auto root_victim = mount_root / "victim";
  Common::File root_victim_file;
  Check(root_victim_file.Create(root_victim), "create mount-root victim fixture");
  root_victim_file.Close();
  SetUnixWriteTime(root_victim, 1500000000000000000);
  const auto dotdot_link = mount_root / "utimes-dotdot-link";
  std::filesystem::create_directory_symlink(link_target_dir, dotdot_link, link_error);
  if (!link_error) {
    FileSystem::FileStat link_stat {};
    const auto root_victim_before = Common::File::GetTimes(root_victim);
    Check(utimes("/savedata0/utimes-dotdot-link/../victim", times) == OK &&
              FileSystem::KernelStat("/savedata0/utimes-link-target/victim", &link_stat) == OK &&
              link_stat.st_mtim.tv_sec == 1700000000,
          "parent traversal after a directory symlink follows the symlink target");
    const Kernel::KernelTimeval second_times[2] {{1710000000, 0}, {1720000000, 0}};
    Check(utimes("/savedata0/utimes-dotdot-link/../temp/../victim", second_times) == OK &&
              FileSystem::KernelStat("/savedata0/utimes-link-target/victim", &link_stat) == OK &&
              link_stat.st_mtim.tv_sec == 1720000000,
          "multiple parent traversals after a directory symlink use resolved directories");
    const auto root_victim_after = Common::File::GetTimes(root_victim);
    Check(root_victim_before && root_victim_after &&
              root_victim_before->write_ns == root_victim_after->write_ns,
          "parent traversal after a directory symlink does not update the mount-root file");
    std::filesystem::remove(dotdot_link, link_error);
  }
  std::filesystem::remove_all(link_target_root, link_error);
  Check(Common::File::DeleteFile(root_victim), "remove symlink parent traversal fixtures");

  const auto write_only_host = mount_root / "utimes-write-only.dat";
  Common::File write_only;
  Check(write_only.Create(write_only_host), "create write-only utimes fixture");
  write_only.Close();
  std::error_code permission_error;
  std::filesystem::permissions(write_only_host, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, permission_error);
  if (!permission_error) {
    Check(utimes("/savedata0/utimes-write-only.dat", times) == OK &&
              FileSystem::KernelStat("/savedata0/utimes-write-only.dat", &stat) == OK &&
              stat.st_mtim.tv_sec == 1700000000,
          "sceKernelUtimes updates a write-only file without read permission");
  }
  std::filesystem::permissions(write_only_host,
                               std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace, permission_error);
  Check(Common::File::DeleteFile(write_only_host), "remove write-only utimes fixture");

  const auto mutation_target = mount_root / "utimes-mutation-target.dat";
  Common::File mutation_file;
  Check(mutation_file.Create(mutation_target), "create symlink mutation target fixture");
  mutation_file.Close();
  const auto replace_source = mount_root / "utimes-replace-source";
  const auto replace_destination = mount_root / "utimes-replace-destination";
  Common::File replace_source_file;
  Common::File replace_destination_file;
  Check(replace_source_file.Create(replace_source) &&
            replace_destination_file.Create(replace_destination),
        "create rename replacement fixtures");
  replace_source_file.Close();
  replace_destination_file.Close();
  Check(FileSystem::KernelRename("/savedata0/utimes-replace-source",
                                 "/savedata0/utimes-replace-destination") == OK &&
            std::filesystem::symlink_status(replace_source).type() ==
                std::filesystem::file_type::not_found &&
            std::filesystem::is_regular_file(replace_destination) &&
            has_rename_recovery_artifact(mount_root) == false,
        "rename replaces an existing destination and removes its backup");
  Check(Common::File::DeleteFile(replace_destination), "remove rename replacement fixture");
  const auto stale_unlink_old = mount_root / "utimes-stale-unlink-old";
  const auto stale_unlink_source = mount_root / "utimes-stale-unlink-source";
  Common::File stale_unlink_old_file;
  Common::File stale_unlink_source_file;
  Check(stale_unlink_old_file.Create(stale_unlink_old) &&
            stale_unlink_source_file.Create(stale_unlink_source),
        "create stale descriptor rename fixtures");
  stale_unlink_old_file.Close();
  stale_unlink_source_file.Close();
  const int stale_unlink_fd =
      FileSystem::KernelOpen("/savedata0/utimes-stale-unlink-old", 0x602, 0777);
  Check(stale_unlink_fd >= 3 &&
            FileSystem::KernelRename("/savedata0/utimes-stale-unlink-source",
                                     "/savedata0/utimes-stale-unlink-old") == OK &&
            has_rename_recovery_artifact(mount_root) == false,
        "rename replaces a destination with a retained descriptor");
  Check(FileSystem::KernelUnlink("/savedata0/utimes-stale-unlink-old") == OK &&
            !std::filesystem::exists(stale_unlink_old) &&
            !std::filesystem::exists(stale_unlink_source),
        "unlink removes the current directory entry after an overwrite rename");
  Check(FileSystem::KernelClose(stale_unlink_fd) == OK,
        "close retained overwrite rename descriptor");
  const auto long_source = mount_root / std::string(255, 's');
  const auto long_destination = mount_root / std::string(255, 'd');
  Common::File long_source_file;
  Common::File long_destination_file;
  Check(long_source_file.Create(long_source) && long_destination_file.Create(long_destination),
        "create long-name rename replacement fixtures");
  long_source_file.Close();
  long_destination_file.Close();
  const std::string long_source_guest = "/savedata0/" + long_source.filename().string();
  const std::string long_destination_guest =
      "/savedata0/" + long_destination.filename().string();
  Check(FileSystem::KernelRename(long_source_guest.c_str(),
                                 long_destination_guest.c_str()) == OK &&
            std::filesystem::symlink_status(long_source).type() ==
                std::filesystem::file_type::not_found &&
            std::filesystem::is_regular_file(long_destination) &&
            has_rename_recovery_artifact(mount_root) == false,
        "rename replaces a maximum-length destination using a short backup name");
  Check(Common::File::DeleteFile(long_destination), "remove long-name rename fixture");
  const auto missing_parent_dir = mount_root / "utimes-rename-missing-parent";
  std::filesystem::create_directories(missing_parent_dir);
  Common::File missing_parent_source;
  Check(missing_parent_source.Create(missing_parent_dir / "source"),
        "create missing-parent rename source fixture");
  missing_parent_source.Close();
  Check(FileSystem::KernelRename("/savedata0/utimes-rename-missing-parent/source",
                                 "/savedata0/utimes-rename-missing-parent/newdir/dest") ==
                OK &&
            !std::filesystem::exists(missing_parent_dir / "source") &&
            std::filesystem::is_regular_file(missing_parent_dir / "newdir" / "dest") &&
            has_rename_recovery_artifact(missing_parent_dir) == false &&
            has_rename_recovery_artifact(missing_parent_dir / "newdir") == false,
        "rename creates a missing destination parent directory");
  std::filesystem::remove_all(missing_parent_dir);
#ifndef _WIN32
  const auto no_read_dir = mount_root / "utimes-no-read-rename";
  std::filesystem::create_directories(no_read_dir);
  Common::File no_read_source;
  Common::File no_read_destination;
  Check(no_read_source.Create(no_read_dir / "source") &&
            no_read_destination.Create(no_read_dir / "destination"),
        "create no-read rename directory fixtures");
  no_read_source.Close();
  no_read_destination.Close();
  std::error_code no_read_error;
  std::filesystem::permissions(no_read_dir,
                               std::filesystem::perms::owner_write |
                                   std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::replace, no_read_error);
  std::error_code no_read_probe_error;
  {
    std::filesystem::directory_iterator no_read_probe(no_read_dir, no_read_probe_error);
  }
  if (!no_read_error && no_read_probe_error) {
    Check(FileSystem::KernelRename("/savedata0/utimes-no-read-rename/source",
                                   "/savedata0/utimes-no-read-rename/destination") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(no_read_dir / "source") &&
              std::filesystem::is_regular_file(no_read_dir / "destination") &&
              !std::filesystem::exists(no_read_dir / ".kyty-rename-0") &&
              !std::filesystem::exists(no_read_dir / ".kyty-rename-0.meta"),
          "rename refuses a destination in a directory whose recovery scan fails");
    Check(FileSystem::KernelRename("/savedata0/utimes-no-read-rename/destination",
                                   "/savedata0/utimes-no-read-rename/moved") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(no_read_dir / "destination") &&
              !std::filesystem::exists(no_read_dir / "moved"),
          "rename refuses a vacant destination without directory read permission");
  }
  std::filesystem::permissions(no_read_dir, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace, no_read_error);
  std::filesystem::remove_all(no_read_dir);
#endif
  const auto recovery_dir = mount_root / "utimes-rename-recovery";
  std::filesystem::create_directories(recovery_dir);
  const auto interrupted_backup = recovery_dir / ".kyty-rename-0";
  const auto interrupted_meta = recovery_dir / ".kyty-rename-0.meta";
  const auto recovery_source = recovery_dir / "source";
  Common::File recovery_backup_file;
  Common::File recovery_source_file;
  Common::File recovery_meta_file;
  Check(recovery_backup_file.Create(interrupted_backup) &&
            recovery_source_file.Create(recovery_source) &&
            recovery_meta_file.Create(interrupted_meta),
        "create interrupted rename recovery fixtures");
  uint32_t recovery_written = 0;
  recovery_backup_file.Write("o", 1, &recovery_written);
  recovery_backup_file.Close();
  recovery_source_file.Close();
  const std::string recovery_destination_name = "utimes-restored.dat";
  const std::string recovery_source_string = Common::PathToString(recovery_source);
  sys_file_identity_t recovery_source_identity {};
  const bool recovery_source_known =
      SysFileGetEntryIdentity(recovery_source, recovery_source_identity);
  sys_file_identity_t recovery_backup_identity {};
  const bool recovery_backup_known =
      SysFileGetEntryIdentity(interrupted_backup, recovery_backup_identity);
  const std::string recovery_meta =
      "kyty-rename-v2\nstate=staged\nsource_identity=" +
      std::string(recovery_source_known ? "1" : "0") + "\nsource_device=" +
      std::to_string(recovery_source_identity.device) + "\nsource_inode=" +
      std::to_string(recovery_source_identity.inode) + "\nbackup_identity=" +
      std::string(recovery_backup_known ? "1" : "0") + "\nbackup_device=" +
      std::to_string(recovery_backup_identity.device) + "\nbackup_inode=" +
      std::to_string(recovery_backup_identity.inode) + "\ndestination_length=" +
      std::to_string(recovery_destination_name.size()) + "\nsource_length=" +
      std::to_string(recovery_source_string.size()) + "\n" + recovery_destination_name +
      recovery_source_string;
  recovery_meta_file.Write(recovery_meta.data(),
                           static_cast<uint32_t>(recovery_meta.size()),
                           &recovery_written);
  recovery_meta_file.Close();
  Check(FileSystem::KernelOpen("/savedata0/utimes-rename-recovery/.kyty-rename-0.meta", 0, 0) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "guest paths cannot access rename recovery namespace");
  const auto recovery_alias = recovery_dir / "utimes-recovery-alias";
  std::filesystem::create_symlink(interrupted_meta, recovery_alias, link_error);
  if (!link_error) {
    Check(FileSystem::KernelOpen("/savedata0/utimes-rename-recovery/utimes-recovery-alias",
                                 0, 0) == Libs::LibKernel::KERNEL_ERROR_ENOENT,
          "symlink aliases cannot access rename recovery records");
  }
  const auto legacy_temp = recovery_dir / ".kyty-rename-legacy.meta.tmp-0";
  Common::File legacy_temp_file;
  Check(legacy_temp_file.Create(legacy_temp), "create legacy recovery temp fixture");
  legacy_temp_file.Close();
  Check(FileSystem::KernelRename("/savedata0/utimes-rename-recovery/source",
                                 "/savedata0/utimes-rename-recovery/other-destination") == OK &&
            std::filesystem::is_regular_file(recovery_dir / "utimes-restored.dat") &&
            !std::filesystem::exists(interrupted_backup) &&
            !std::filesystem::exists(interrupted_meta) &&
            std::filesystem::exists(legacy_temp) &&
            std::filesystem::is_regular_file(recovery_dir / "other-destination"),
        "later rename reconciles an interrupted destination backup without deleting legacy temps");
  std::filesystem::remove_all(recovery_dir);

  const auto malformed_utf8_meta_dir = mount_root / "utimes-malformed-utf8-meta";
  std::filesystem::create_directories(malformed_utf8_meta_dir);
  const auto malformed_utf8_meta = malformed_utf8_meta_dir / ".kyty-rename-0.meta";
  {
    const std::string destination = std::string("d") + static_cast<char>(0xFF);
    const std::string source = std::string("s") + static_cast<char>(0xFF);
    const std::string contents =
        std::string(Common::kRenameBackupMagic) + "state=staged\ndestination_length=" +
        std::to_string(destination.size()) + "\nsource_length=" +
        std::to_string(source.size()) + "\n" + destination + source;
    Common::File meta_file;
    Check(meta_file.Create(malformed_utf8_meta),
          "create malformed UTF-8 recovery metadata fixture");
    uint32_t written = 0;
    meta_file.Write(contents.data(), static_cast<uint32_t>(contents.size()), &written);
    meta_file.Close();
  }
  Check(FileSystem::KernelOpen("/savedata0/utimes-malformed-utf8-meta/created.dat", 0x202,
                               0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(malformed_utf8_meta_dir / "created.dat") &&
            std::filesystem::is_regular_file(malformed_utf8_meta),
        "malformed UTF-8 recovery metadata blocks mutation and is preserved");
  std::filesystem::remove_all(malformed_utf8_meta_dir);

  const auto nul_claim_meta_dir = mount_root / "utimes-nul-claim-meta";
  std::filesystem::create_directories(nul_claim_meta_dir);
  const auto nul_claim_backup = nul_claim_meta_dir / ".kyty-rename-0";
  const auto nul_claim_meta = nul_claim_meta_dir / ".kyty-rename-0.meta";
  {
    Common::File backup_file;
    Check(backup_file.Create(nul_claim_backup), "create NUL-claim recovery backup fixture");
    uint32_t backup_written = 0;
    backup_file.Write("old", 3, &backup_written);
    backup_file.Close();
    const std::string destination = "destination.dat";
    const std::string source = "source";
    const std::string claim = std::string(".kyty-rename-0.meta.tmp-retire-") + '\0' + "0";
    const std::string contents =
        std::string(Common::kRenameBackupMagic) + "state=staged\nbackup_claim=" + claim +
        "\ndestination_length=" + std::to_string(destination.size()) +
        "\nsource_length=" + std::to_string(source.size()) + "\n" + destination + source;
    Common::File meta_file;
    Check(meta_file.Create(nul_claim_meta), "create NUL-claim recovery metadata fixture");
    uint32_t meta_written = 0;
    meta_file.Write(contents.data(), static_cast<uint32_t>(contents.size()), &meta_written);
    meta_file.Close();
  }
  Check(FileSystem::KernelOpen("/savedata0/utimes-nul-claim-meta/created.dat", 0x202, 0666) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(nul_claim_meta_dir / "created.dat") &&
            std::filesystem::is_regular_file(nul_claim_backup) &&
            std::filesystem::exists(nul_claim_meta),
        "a metadata record with a NUL in backup_claim is preserved and blocks mutations");
  std::filesystem::remove_all(nul_claim_meta_dir);

  const auto malformed_utf8_pointer_dir = mount_root / "utimes-malformed-utf8-pointer";
  std::filesystem::create_directories(malformed_utf8_pointer_dir);
  const auto malformed_utf8_pointer =
      malformed_utf8_pointer_dir / ".kyty-rename-src-0.meta";
  {
    const std::string contents =
        std::string(Common::kRenamePointerMagic) + "1\n/tmp/" + static_cast<char>(0xFF);
    Common::File pointer_file;
    Check(pointer_file.Create(malformed_utf8_pointer),
          "create malformed UTF-8 recovery pointer fixture");
    uint32_t written = 0;
    pointer_file.Write(contents.data(), static_cast<uint32_t>(contents.size()), &written);
    pointer_file.Close();
  }
  Check(FileSystem::KernelOpen("/savedata0/utimes-malformed-utf8-pointer/created.dat", 0x202,
                               0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(malformed_utf8_pointer_dir / "created.dat") &&
            std::filesystem::is_regular_file(malformed_utf8_pointer),
        "malformed UTF-8 recovery pointer blocks mutation and is preserved");
  std::filesystem::remove_all(malformed_utf8_pointer_dir);

  const auto create_interrupted_rename_fixture =
      [&](const std::filesystem::path& directory, const std::string& destination_name,
          const std::string& state = "staged",
          const std::filesystem::path& backup_link_target = {},
          const std::filesystem::path& recorded_source_path = {},
          bool record_backup_identity = true,
          const std::string& backup_claim_name = {},
          std::optional<uint64_t> source_device_override = std::nullopt,
          std::optional<uint64_t> backup_device_override = std::nullopt,
          std::optional<uint64_t> dir_device_override = std::nullopt,
          std::optional<uint64_t> dir_inode_override = std::nullopt) {
        std::filesystem::create_directories(directory);
        const auto backup_path = directory / ".kyty-rename-0";
        const auto backup_entry =
            backup_claim_name.empty() ? backup_path : directory / backup_claim_name;
        const auto source_path = directory / "source";
        const auto meta_path   = directory / ".kyty-rename-0.meta";
        Common::File backup_file;
        Common::File source_file;
        Common::File meta_file;
        if (!backup_link_target.empty()) {
          std::error_code link_error;
          std::filesystem::create_directory_symlink(backup_link_target, backup_path,
                                                    link_error);
          if (link_error || !source_file.Create(source_path) || !meta_file.Create(meta_path)) {
            return false;
          }
        } else if (!backup_file.Create(backup_entry) || !source_file.Create(source_path) ||
                   !meta_file.Create(meta_path)) {
          return false;
        }
        uint32_t written = 0;
        if (backup_link_target.empty()) {
          backup_file.Write("o", 1, &written);
          backup_file.Close();
        }
        source_file.Close();
        sys_file_identity_t source_identity {};
        const bool source_known = SysFileGetEntryIdentity(source_path, source_identity);
        sys_file_identity_t backup_identity {};
        const bool backup_known =
            record_backup_identity && SysFileGetEntryIdentity(backup_entry, backup_identity);
        const std::string source_string = Common::PathToString(
            recorded_source_path.empty() ? source_path : recorded_source_path);
        sys_file_identity_t directory_identity {};
        const bool directory_identity_known =
            SysFileGetEntryIdentity(directory, directory_identity);
        std::string meta = "kyty-rename-v2\nstate=" + state + "\nsource_identity=" +
                           std::string(source_known ? "1" : "0") + "\nsource_device=" +
                           std::to_string(source_device_override.value_or(
                               source_identity.device)) +
                           "\nsource_inode=" + std::to_string(source_identity.inode) + "\n";
        if (record_backup_identity) {
          meta += "backup_identity=" + std::string(backup_known ? "1" : "0") +
                  "\nbackup_device=" +
                  std::to_string(backup_device_override.value_or(backup_identity.device)) +
                  "\nbackup_inode=" + std::to_string(backup_identity.inode) + "\n";
        }
        if (!backup_claim_name.empty()) {
          meta += "backup_claim=" + backup_claim_name + "\n";
        }
        if (directory_identity_known &&
            (dir_device_override.has_value() || dir_inode_override.has_value())) {
          meta += "dir_identity=1\ndir_device=" +
                  std::to_string(dir_device_override.value_or(directory_identity.device)) +
                  "\ndir_inode=" +
                  std::to_string(dir_inode_override.value_or(directory_identity.inode)) +
                  "\n";
        }
        meta += "destination_length=" + std::to_string(destination_name.size()) +
                "\nsource_length=" + std::to_string(source_string.size()) + "\n" +
                destination_name + source_string;
        meta_file.Write(meta.data(), static_cast<uint32_t>(meta.size()), &written);
        meta_file.Close();
        return true;
      };
  const auto has_quarantine_artifact = [](const std::filesystem::path& directory) {
    std::optional<bool> result  = false;
    std::error_code     error;
    for (std::filesystem::directory_iterator entry(directory, error), end;
         !error && entry != end; entry.increment(error)) {
      if (Common::PathToString(entry->path().filename())
              .find(".meta.tmp-quarantine-") != std::string::npos) {
        result = true;
        break;
      }
    }
    if (error) {
      return std::optional<bool> {};
    }
    return result;
  };
#if defined(__linux__)
  if (geteuid() != 0) {
    const auto unreadable_scan_dir = mount_root / "utimes-unreadable-scan";
    std::filesystem::create_directories(unreadable_scan_dir);
    Common::File unreadable_scan_artifact;
    const bool unreadable_scan_created =
        unreadable_scan_artifact.Create(unreadable_scan_dir / ".kyty-rename-0");
    unreadable_scan_artifact.Close();
    std::error_code unreadable_scan_error;
    std::filesystem::permissions(unreadable_scan_dir, std::filesystem::perms::none,
                                 std::filesystem::perm_options::replace,
                                 unreadable_scan_error);
    const bool unreadable_scan_denied =
        !unreadable_scan_error &&
        has_rename_recovery_artifact(unreadable_scan_dir) == std::nullopt &&
        has_quarantine_artifact(unreadable_scan_dir) == std::nullopt;
    std::filesystem::permissions(unreadable_scan_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace,
                                 unreadable_scan_error);
    std::filesystem::remove_all(unreadable_scan_dir);
    Check(unreadable_scan_created && unreadable_scan_denied,
          "artifact scans report failure instead of false when the directory is unreadable");
  }
#endif
#if defined(__linux__)
  if (geteuid() != 0) {
    const auto unreadable_mutation_dir = mount_root / "utimes-unreadable-mutation";
    Check(create_interrupted_rename_fixture(unreadable_mutation_dir, "blocked",
                                            "installing"),
          "create unreadable mutation recovery fixture");
    const auto unreadable_mutation_target = unreadable_mutation_dir / "target.dat";
    const auto unreadable_mutation_renamed = unreadable_mutation_dir / "renamed.dat";
    const auto unreadable_mutation_outside =
        mount_root / "utimes-unreadable-mutation-outside.dat";
    Common::File unreadable_mutation_file;
    Check(unreadable_mutation_file.Create(unreadable_mutation_target),
          "create unreadable mutation target fixture");
    unreadable_mutation_file.Close();
    Common::File unreadable_mutation_outside_file;
    Check(unreadable_mutation_outside_file.Create(unreadable_mutation_outside),
          "create unreadable mutation outside fixture");
    unreadable_mutation_outside_file.Close();
    std::error_code unreadable_mutation_error;
    std::filesystem::permissions(unreadable_mutation_dir,
                                 std::filesystem::perms::owner_write |
                                     std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::replace,
                                 unreadable_mutation_error);
    const bool unreadable_mutation_ready = !unreadable_mutation_error;
    const bool unreadable_unlink_blocked =
        unreadable_mutation_ready &&
        FileSystem::KernelUnlink("/savedata0/utimes-unreadable-mutation/target.dat") ==
            Libs::LibKernel::KERNEL_ERROR_EIO;
    const bool unreadable_rename_source_blocked =
        unreadable_mutation_ready &&
        FileSystem::KernelRename("/savedata0/utimes-unreadable-mutation/target.dat",
                                 "/savedata0/utimes-unreadable-mutation/renamed.dat") ==
            Libs::LibKernel::KERNEL_ERROR_EIO;
    const bool unreadable_rename_destination_blocked =
        unreadable_mutation_ready &&
        FileSystem::KernelRename(
            "/savedata0/utimes-unreadable-mutation-outside.dat",
            "/savedata0/utimes-unreadable-mutation/renamed.dat") ==
            Libs::LibKernel::KERNEL_ERROR_EIO;
    const bool unreadable_open_blocked =
        unreadable_mutation_ready &&
        FileSystem::KernelOpen("/savedata0/utimes-unreadable-mutation/created.dat", 0x202,
                               0666) == Libs::LibKernel::KERNEL_ERROR_EIO;
    const bool unreadable_mkdir_blocked =
        unreadable_mutation_ready &&
        FileSystem::KernelMkdir("/savedata0/utimes-unreadable-mutation/newdir", 0777) ==
            Libs::LibKernel::KERNEL_ERROR_EIO;
    std::filesystem::permissions(unreadable_mutation_dir,
                                 std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace,
                                 unreadable_mutation_error);
    Check(unreadable_mutation_ready && unreadable_unlink_blocked &&
              unreadable_rename_source_blocked &&
              unreadable_rename_destination_blocked && unreadable_open_blocked &&
              unreadable_mkdir_blocked &&
              std::filesystem::is_regular_file(unreadable_mutation_target) &&
              !std::filesystem::exists(unreadable_mutation_renamed) &&
              !std::filesystem::exists(unreadable_mutation_dir / "created.dat") &&
              !std::filesystem::exists(unreadable_mutation_dir / "newdir") &&
              std::filesystem::is_regular_file(unreadable_mutation_outside) &&
              std::filesystem::is_regular_file(unreadable_mutation_dir / ".kyty-rename-0") &&
              std::filesystem::exists(unreadable_mutation_dir / ".kyty-rename-0.meta"),
          "unlink, rename, open with create and mkdir refuse mutation when the recovery "
          "directory scan fails");
    std::filesystem::remove_all(unreadable_mutation_dir);
    std::filesystem::remove(unreadable_mutation_outside);
  }
#endif
#if defined(__linux__)
  if (geteuid() != 0) {
    const auto unknown_source_dest_dir =
        mount_root / "utimes-installing-unknown-source-dest";
    const auto unknown_source_dir = mount_root / "utimes-installing-unknown-source-src";
    const auto unknown_source_path = unknown_source_dir / "source";
    const auto unknown_destination = unknown_source_dest_dir / "destination.dat";
    std::filesystem::create_directories(unknown_source_dir);
    Check(create_interrupted_rename_fixture(unknown_source_dest_dir, "destination.dat",
                                            "installing", {}, unknown_source_path),
          "create installing unknown-source recovery fixture");
    std::error_code unknown_error;
    std::filesystem::rename(unknown_source_dest_dir / "source", unknown_source_path,
                            unknown_error);
    std::error_code unknown_link_error;
    if (!unknown_error) {
      std::filesystem::create_hard_link(unknown_source_path, unknown_destination,
                                        unknown_link_error);
    }
    std::filesystem::permissions(unknown_source_dir, std::filesystem::perms::owner_read,
                                 std::filesystem::perm_options::replace, unknown_error);
    const bool unknown_permissions_ready = !unknown_error && !unknown_link_error;
    FileSystem::FileStat unknown_stat {};
    const int unknown_stat_result =
        unknown_permissions_ready
            ? FileSystem::KernelStat(
                  "/savedata0/utimes-installing-unknown-source-dest/destination.dat",
                  &unknown_stat)
            : Libs::LibKernel::KERNEL_ERROR_EIO;
    const bool unknown_unlink_blocked =
        unknown_permissions_ready &&
        FileSystem::KernelUnlink(
            "/savedata0/utimes-installing-unknown-source-dest/destination.dat") ==
            Libs::LibKernel::KERNEL_ERROR_EIO;
    const bool unknown_retained =
        unknown_permissions_ready &&
        std::filesystem::is_regular_file(unknown_source_dest_dir / ".kyty-rename-0") &&
        std::filesystem::exists(unknown_source_dest_dir / ".kyty-rename-0.meta") &&
        std::filesystem::is_regular_file(unknown_destination);
    std::filesystem::permissions(unknown_source_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, unknown_error);
    const int unknown_stat_after =
        FileSystem::KernelStat(
            "/savedata0/utimes-installing-unknown-source-dest/destination.dat",
            &unknown_stat);
    const bool unknown_resolved =
        unknown_stat_after == OK &&
        std::filesystem::is_regular_file(unknown_destination) &&
        !std::filesystem::exists(unknown_source_path) &&
        !std::filesystem::exists(unknown_source_dest_dir / ".kyty-rename-0") &&
        !std::filesystem::exists(unknown_source_dest_dir / ".kyty-rename-0.meta");
    Check(unknown_permissions_ready && unknown_stat_result == OK && unknown_unlink_blocked &&
              unknown_retained && unknown_resolved,
          "installing replay retains recovery evidence when the source identity query is "
          "denied");
    std::filesystem::remove_all(unknown_source_dest_dir);
    std::filesystem::remove_all(unknown_source_dir);
  }
#endif
  const auto open_recovery_dir = mount_root / "utimes-open-recovery";
  Check(create_interrupted_rename_fixture(open_recovery_dir, "restored-by-open.dat"),
        "create open recovery fixture");
  const int recovered_fd =
      FileSystem::KernelOpen("/savedata0/utimes-open-recovery/restored-by-open.dat", 0, 0);
  Check(recovered_fd >= 3 &&
            std::filesystem::is_regular_file(open_recovery_dir / "restored-by-open.dat") &&
            !std::filesystem::exists(open_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(open_recovery_dir / ".kyty-rename-0.meta"),
        "open reconciles an interrupted rename before checking the destination");
  if (recovered_fd >= 3) {
    FileSystem::KernelClose(recovered_fd);
  }
  std::filesystem::remove_all(open_recovery_dir);
  const auto stat_recovery_dir = mount_root / "utimes-stat-recovery";
  Check(create_interrupted_rename_fixture(stat_recovery_dir, "restored-by-stat.dat"),
        "create stat recovery fixture");
  FileSystem::FileStat recovered_stat {};
  Check(FileSystem::KernelStat("/savedata0/utimes-stat-recovery/restored-by-stat.dat",
                               &recovered_stat) == OK &&
            std::filesystem::is_regular_file(stat_recovery_dir / "restored-by-stat.dat") &&
            !std::filesystem::exists(stat_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(stat_recovery_dir / ".kyty-rename-0.meta"),
        "stat reconciles an interrupted rename before reporting the destination");
  std::filesystem::remove_all(stat_recovery_dir);
  const auto missing_source_recovery_dir = mount_root / "utimes-missing-source-recovery";
  Check(create_interrupted_rename_fixture(missing_source_recovery_dir,
                                           "restored-without-source.dat"),
        "create missing-source recovery fixture");
  std::filesystem::remove(missing_source_recovery_dir / "source");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-missing-source-recovery/restored-without-source.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                missing_source_recovery_dir / "restored-without-source.dat") &&
            std::filesystem::file_size(
                missing_source_recovery_dir / "restored-without-source.dat") == 1 &&
            !std::filesystem::exists(missing_source_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(missing_source_recovery_dir / ".kyty-rename-0.meta"),
        "recovery restores an interrupted destination after the source is removed");
  std::filesystem::remove_all(missing_source_recovery_dir);

  const auto installed_recovery_dir = mount_root / "utimes-installed-recovery";
  Check(create_interrupted_rename_fixture(installed_recovery_dir, "retired-installed.dat",
                                          "installed"),
        "create installed-state recovery fixture");
  Check(FileSystem::KernelStat("/savedata0/utimes-installed-recovery/retired-installed.dat",
                               &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(installed_recovery_dir / "retired-installed.dat") &&
            !std::filesystem::exists(installed_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(installed_recovery_dir / ".kyty-rename-0.meta"),
        "installed recovery cleans up without restoring a retired destination");
  std::filesystem::remove_all(installed_recovery_dir);

  const auto installing_recovery_dir = mount_root / "utimes-installing-recovery";
  Check(create_interrupted_rename_fixture(installing_recovery_dir,
                                          "restored-installing.dat", "installing"),
        "create installing-state recovery fixture");
  Check(FileSystem::KernelStat("/savedata0/utimes-installing-recovery/restored-installing.dat",
                               &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                installing_recovery_dir / "restored-installing.dat") &&
            std::filesystem::file_size(
                installing_recovery_dir / "restored-installing.dat") == 1 &&
            std::filesystem::is_regular_file(installing_recovery_dir / "source") &&
            !std::filesystem::exists(installing_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(installing_recovery_dir / ".kyty-rename-0.meta"),
        "installing recovery restores the destination backup when the source remains");
  std::filesystem::remove_all(installing_recovery_dir);

  const auto installing_missing_recovery_dir =
      mount_root / "utimes-installing-missing-recovery";
  Check(create_interrupted_rename_fixture(installing_missing_recovery_dir,
                                          "retired-installing.dat", "installing"),
        "create installing-state missing-source recovery fixture");
  std::filesystem::remove(installing_missing_recovery_dir / "source");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-installing-missing-recovery/retired-installing.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                installing_missing_recovery_dir / "retired-installing.dat") &&
            std::filesystem::file_size(
                installing_missing_recovery_dir / "retired-installing.dat") == 1 &&
            !std::filesystem::exists(installing_missing_recovery_dir / "source") &&
            !std::filesystem::exists(installing_missing_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(
                installing_missing_recovery_dir / ".kyty-rename-0.meta"),
        "installing recovery restores the destination backup when source and destination are "
        "both absent");
  std::filesystem::remove_all(installing_missing_recovery_dir);

  const auto installing_destination_recovery_dir =
      mount_root / "utimes-installing-destination-recovery";
  Check(create_interrupted_rename_fixture(installing_destination_recovery_dir,
                                          "matched-installing.dat", "installing"),
        "create installing-state matched-destination recovery fixture");
  std::error_code hard_link_error;
  std::filesystem::create_hard_link(installing_destination_recovery_dir / "source",
                                    installing_destination_recovery_dir /
                                        "matched-installing.dat",
                                    hard_link_error);
  Check(!hard_link_error &&
            FileSystem::KernelStat(
                "/savedata0/utimes-installing-destination-recovery/matched-installing.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                installing_destination_recovery_dir / "matched-installing.dat") &&
            !std::filesystem::exists(installing_destination_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(
                installing_destination_recovery_dir / ".kyty-rename-0.meta"),
        "installing recovery cleans up the backup when the destination matches source");
  std::filesystem::remove_all(installing_destination_recovery_dir);

  const auto installing_duplicate_source_dir =
      mount_root / "utimes-installing-duplicate-source";
  Check(create_interrupted_rename_fixture(installing_duplicate_source_dir,
                                          "destination.dat", "installing"),
        "create installing duplicate-source fixture");
  std::error_code installing_duplicate_link_error;
  std::filesystem::create_hard_link(installing_duplicate_source_dir / "source",
                                    installing_duplicate_source_dir / "destination.dat",
                                    installing_duplicate_link_error);
  sys_file_identity_t installing_duplicate_source_identity {};
  sys_file_identity_t installing_duplicate_destination_identity {};
  const bool          installing_duplicate_ready =
      !installing_duplicate_link_error &&
      SysFileGetEntryIdentity(installing_duplicate_source_dir / "source",
                              installing_duplicate_source_identity) &&
      SysFileGetEntryIdentity(installing_duplicate_source_dir / "destination.dat",
                              installing_duplicate_destination_identity) &&
      installing_duplicate_source_identity.device ==
          installing_duplicate_destination_identity.device &&
      installing_duplicate_source_identity.inode ==
          installing_duplicate_destination_identity.inode;
  {
    Common::File unrelated;
    Check(installing_duplicate_ready &&
              unrelated.Create(installing_duplicate_source_dir / "unrelated.dat"),
          "create installing duplicate-source mutation target");
    unrelated.Close();
  }
  sys_file_identity_t installing_duplicate_destination_after {};
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-installing-duplicate-source/unrelated.dat",
            "/savedata0/utimes-installing-duplicate-source/renamed.dat") == OK &&
            !std::filesystem::exists(installing_duplicate_source_dir / "source") &&
            std::filesystem::is_regular_file(
                installing_duplicate_source_dir / "destination.dat") &&
            std::filesystem::file_size(
                installing_duplicate_source_dir / "destination.dat") == 0 &&
            SysFileGetEntryIdentity(installing_duplicate_source_dir / "destination.dat",
                                    installing_duplicate_destination_after) &&
            installing_duplicate_destination_after.device ==
                installing_duplicate_source_identity.device &&
            installing_duplicate_destination_after.inode ==
                installing_duplicate_source_identity.inode &&
            !std::filesystem::exists(installing_duplicate_source_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(installing_duplicate_source_dir /
                                     ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(installing_duplicate_source_dir) == false,
        "installing recovery finishes an interrupted duplicate source link and preserves the "
        "destination");
  std::filesystem::remove_all(installing_duplicate_source_dir);

  const auto installing_foreign_source_dir =
      mount_root / "utimes-installing-foreign-source";
  Check(create_interrupted_rename_fixture(installing_foreign_source_dir,
                                          "destination.dat", "installing"),
        "create installing foreign-source fixture");
  std::error_code installing_foreign_link_error;
  std::filesystem::create_hard_link(installing_foreign_source_dir / "source",
                                    installing_foreign_source_dir / "destination.dat",
                                    installing_foreign_link_error);
  std::filesystem::remove(installing_foreign_source_dir / "source");
  {
    Common::File foreign_source;
    Check(!installing_foreign_link_error &&
              foreign_source.Create(installing_foreign_source_dir / "source"),
          "replace source with a foreign entry for installing fixture");
    uint32_t written = 0;
    foreign_source.Write("foreign", 7, &written);
    foreign_source.Close();
  }
  sys_file_identity_t installing_foreign_source_identity {};
  sys_file_identity_t installing_foreign_destination_identity {};
  const bool          installing_foreign_ready =
      SysFileGetEntryIdentity(installing_foreign_source_dir / "source",
                              installing_foreign_source_identity) &&
      SysFileGetEntryIdentity(installing_foreign_source_dir / "destination.dat",
                              installing_foreign_destination_identity);
  Check(installing_foreign_ready &&
            FileSystem::KernelStat(
                "/savedata0/utimes-installing-foreign-source/destination.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                installing_foreign_source_dir / "destination.dat") &&
            std::filesystem::file_size(
                installing_foreign_source_dir / "destination.dat") == 0 &&
            std::filesystem::is_regular_file(installing_foreign_source_dir / "source") &&
            std::filesystem::file_size(installing_foreign_source_dir / "source") == 7 &&
            !std::filesystem::exists(installing_foreign_source_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(installing_foreign_source_dir /
                                     ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(installing_foreign_source_dir) == false,
        "installing recovery with a foreign source preserves the foreign entry and retires "
        "the backup");
  sys_file_identity_t installing_foreign_source_after {};
  sys_file_identity_t installing_foreign_destination_after {};
  Check(SysFileGetEntryIdentity(installing_foreign_source_dir / "source",
                                installing_foreign_source_after) &&
            installing_foreign_source_after.device ==
                installing_foreign_source_identity.device &&
            installing_foreign_source_after.inode ==
                installing_foreign_source_identity.inode &&
            SysFileGetEntryIdentity(installing_foreign_source_dir / "destination.dat",
                                    installing_foreign_destination_after) &&
            installing_foreign_destination_after.device ==
                installing_foreign_destination_identity.device &&
            installing_foreign_destination_after.inode ==
                installing_foreign_destination_identity.inode,
        "installing recovery leaves foreign source and destination identities untouched");
  std::filesystem::remove_all(installing_foreign_source_dir);

  const auto no_replace_temp_duplicate_dir =
      mount_root / "utimes-noreplace-temp-duplicate";
  std::filesystem::create_directories(no_replace_temp_duplicate_dir);
  const std::string no_replace_temp_duplicate_name =
      ".kyty-rename-noreplace-0123456789abcdef0123456789abcdef.meta.tmp-fallback";
  const auto no_replace_temp_duplicate =
      no_replace_temp_duplicate_dir / no_replace_temp_duplicate_name;
  Common::File no_replace_temp_duplicate_file;
  Check(no_replace_temp_duplicate_file.Create(no_replace_temp_duplicate),
        "create duplicate no-replace temp fixture");
  uint32_t no_replace_temp_written = 0;
  no_replace_temp_duplicate_file.Write("dup", 3, &no_replace_temp_written);
  no_replace_temp_duplicate_file.Close();
  std::error_code no_replace_temp_link_error;
  std::filesystem::create_hard_link(no_replace_temp_duplicate,
                                    no_replace_temp_duplicate_dir / "destination.dat",
                                    no_replace_temp_link_error);
  {
    Common::File unrelated;
    Check(!no_replace_temp_link_error &&
              unrelated.Create(no_replace_temp_duplicate_dir / "unrelated.dat"),
          "link duplicate no-replace temp fixture and create mutation target");
    unrelated.Close();
  }
  Check(FileSystem::KernelStat("/savedata0/utimes-noreplace-temp-duplicate/destination.dat",
                               &recovered_stat) == OK &&
            !std::filesystem::exists(no_replace_temp_duplicate) &&
            std::filesystem::is_regular_file(
                no_replace_temp_duplicate_dir / "destination.dat") &&
            std::filesystem::file_size(
                no_replace_temp_duplicate_dir / "destination.dat") == 3 &&
            has_rename_recovery_artifact(no_replace_temp_duplicate_dir) == false,
        "recovery retires a duplicate no-replace fallback temp and preserves its other link");
  std::filesystem::remove_all(no_replace_temp_duplicate_dir);

  const auto no_replace_temp_cross_a_dir =
      mount_root / "utimes-noreplace-temp-crossdir-a";
  const auto no_replace_temp_cross_b_dir =
      mount_root / "utimes-noreplace-temp-crossdir-b";
  std::filesystem::create_directories(no_replace_temp_cross_a_dir);
  std::filesystem::create_directories(no_replace_temp_cross_b_dir);
  const std::string no_replace_temp_cross_name =
      ".kyty-rename-noreplace-00112233445566778899aabbccddeeff.meta.tmp-fallback";
  const auto no_replace_temp_cross_a = no_replace_temp_cross_a_dir / no_replace_temp_cross_name;
  const auto no_replace_temp_cross_b = no_replace_temp_cross_b_dir / "destination.dat";
  Common::File no_replace_temp_cross_file;
  Check(no_replace_temp_cross_file.Create(no_replace_temp_cross_a),
        "create cross-directory duplicate no-replace temp fixture");
  uint32_t no_replace_temp_cross_written = 0;
  no_replace_temp_cross_file.Write("cross", 5, &no_replace_temp_cross_written);
  no_replace_temp_cross_file.Close();
  std::error_code no_replace_temp_cross_link_error;
  std::filesystem::create_hard_link(no_replace_temp_cross_a, no_replace_temp_cross_b,
                                    no_replace_temp_cross_link_error);
  sys_file_identity_t no_replace_temp_cross_identity {};
  const bool          no_replace_temp_cross_identity_known =
      !no_replace_temp_cross_link_error &&
      SysFileGetEntryIdentity(no_replace_temp_cross_a, no_replace_temp_cross_identity);
  Check(no_replace_temp_cross_identity_known &&
            FileSystem::KernelStat(
                "/savedata0/utimes-noreplace-temp-crossdir-a", &recovered_stat) == OK &&
            std::filesystem::is_regular_file(no_replace_temp_cross_a) &&
            std::filesystem::file_size(no_replace_temp_cross_a) == 5 &&
            std::filesystem::is_regular_file(no_replace_temp_cross_b) &&
            std::filesystem::file_size(no_replace_temp_cross_b) == 5 &&
            FileSystem::KernelOpen(
                "/savedata0/utimes-noreplace-temp-crossdir-a/created.dat", 0x202,
                0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(no_replace_temp_cross_a_dir / "created.dat"),
        "recovery preserves a no-replace temp whose only duplicate link is in another "
        "directory and blocks mutation of the temp directory");
  sys_file_identity_t no_replace_temp_cross_after {};
  sys_file_identity_t no_replace_temp_cross_b_after {};
  Check(SysFileGetEntryIdentity(no_replace_temp_cross_a, no_replace_temp_cross_after) &&
            no_replace_temp_cross_after.device ==
                no_replace_temp_cross_identity.device &&
            no_replace_temp_cross_after.inode == no_replace_temp_cross_identity.inode &&
            SysFileGetEntryIdentity(no_replace_temp_cross_b, no_replace_temp_cross_b_after) &&
            no_replace_temp_cross_b_after.device ==
                no_replace_temp_cross_identity.device &&
            no_replace_temp_cross_b_after.inode == no_replace_temp_cross_identity.inode &&
            std::filesystem::file_size(no_replace_temp_cross_a) == 5 &&
            std::filesystem::file_size(no_replace_temp_cross_b) == 5 &&
            !std::filesystem::exists(no_replace_temp_cross_a_dir / ".kyty-rename-0.meta"),
        "cross-directory duplicate no-replace temp and its other-directory link keep their "
        "identities and content after blocked mutation");
  std::filesystem::remove_all(no_replace_temp_cross_a_dir);
  std::filesystem::remove_all(no_replace_temp_cross_b_dir);

  const auto no_replace_temp_sole_dir = mount_root / "utimes-noreplace-temp-sole";
  std::filesystem::create_directories(no_replace_temp_sole_dir);
  const std::string no_replace_temp_sole_name =
      ".kyty-rename-noreplace-fedcba9876543210fedcba9876543210.meta.tmp-fallback";
  const auto no_replace_temp_sole = no_replace_temp_sole_dir / no_replace_temp_sole_name;
  Common::File no_replace_temp_sole_file;
  Check(no_replace_temp_sole_file.Create(no_replace_temp_sole),
        "create sole-link no-replace temp fixture");
  no_replace_temp_sole_file.Write("sole", 4, &no_replace_temp_written);
  no_replace_temp_sole_file.Close();
  sys_file_identity_t no_replace_temp_sole_identity {};
  const bool          no_replace_temp_sole_identity_known =
      SysFileGetEntryIdentity(no_replace_temp_sole, no_replace_temp_sole_identity);
  Check(no_replace_temp_sole_identity_known &&
            FileSystem::KernelStat("/savedata0/utimes-noreplace-temp-sole", &recovered_stat) ==
                OK &&
            std::filesystem::is_regular_file(no_replace_temp_sole) &&
            std::filesystem::file_size(no_replace_temp_sole) == 4 &&
            FileSystem::KernelOpen("/savedata0/utimes-noreplace-temp-sole/created.dat",
                                   0x202, 0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
            FileSystem::KernelRmdir("/savedata0/utimes-noreplace-temp-sole") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_regular_file(no_replace_temp_sole) &&
            std::filesystem::file_size(no_replace_temp_sole) == 4 &&
            !std::filesystem::exists(no_replace_temp_sole_dir / "created.dat"),
        "recovery preserves a sole-link no-replace temp and blocks mutation of its directory");
  sys_file_identity_t no_replace_temp_sole_after {};
  Check(SysFileGetEntryIdentity(no_replace_temp_sole, no_replace_temp_sole_after) &&
            no_replace_temp_sole_after.device == no_replace_temp_sole_identity.device &&
            no_replace_temp_sole_after.inode == no_replace_temp_sole_identity.inode &&
            std::filesystem::file_size(no_replace_temp_sole) == 4,
        "sole-link no-replace temp keeps its content and identity after blocked mutation");
  std::filesystem::remove_all(no_replace_temp_sole_dir);

  const auto binding_cross_a_dir = mount_root / "utimes-binding-crossdir-a";
  const auto binding_cross_b_dir = mount_root / "utimes-binding-crossdir-b";
  std::filesystem::create_directories(binding_cross_a_dir);
  std::filesystem::create_directories(binding_cross_b_dir);
  const std::string binding_cross_name =
      ".kyty-rename-noreplace-0102030405060708090a0b0c0d0e0f10.meta.tmp-fallback";
  const auto binding_cross_temp = binding_cross_a_dir / binding_cross_name;
  const auto binding_cross_binding =
      Common::PathFromUtf8(Common::PathToString(binding_cross_temp) + ".dest");
  const auto binding_cross_destination = binding_cross_b_dir / "destination.dat";
  Common::File binding_cross_file;
  Common::File binding_cross_binding_file;
  Check(binding_cross_file.Create(binding_cross_temp) &&
            binding_cross_binding_file.Create(binding_cross_binding),
        "create cross-directory binding recovery fixtures");
  uint32_t binding_cross_written = 0;
  binding_cross_file.Write("bind", 4, &binding_cross_written);
  binding_cross_file.Close();
  const std::string binding_cross_contents =
      Common::PathToString(binding_cross_destination);
  binding_cross_binding_file.Write(binding_cross_contents.data(),
                                   static_cast<uint32_t>(binding_cross_contents.size()),
                                   &binding_cross_written);
  binding_cross_binding_file.Close();
  std::error_code binding_cross_link_error;
  std::filesystem::create_hard_link(binding_cross_temp, binding_cross_destination,
                                    binding_cross_link_error);
  sys_file_identity_t binding_cross_identity {};
  sys_file_identity_t binding_cross_destination_identity {};
  const bool          binding_cross_ready =
      !binding_cross_link_error &&
      SysFileGetEntryIdentity(binding_cross_temp, binding_cross_identity) &&
      SysFileGetEntryIdentity(binding_cross_destination,
                              binding_cross_destination_identity) &&
      binding_cross_identity.device == binding_cross_destination_identity.device &&
      binding_cross_identity.inode == binding_cross_destination_identity.inode;
  {
    Common::File unrelated;
    Check(binding_cross_ready &&
              unrelated.Create(binding_cross_a_dir / "unrelated.dat"),
          "create cross-directory binding mutation target");
    unrelated.Close();
  }
  sys_file_identity_t binding_cross_destination_after {};
  Check(binding_cross_ready &&
            FileSystem::KernelStat("/savedata0/utimes-binding-crossdir-a/unrelated.dat",
                                   &recovered_stat) == OK &&
            !std::filesystem::exists(binding_cross_temp) &&
            !std::filesystem::exists(binding_cross_binding) &&
            std::filesystem::is_regular_file(binding_cross_destination) &&
            std::filesystem::file_size(binding_cross_destination) == 4 &&
            SysFileGetEntryIdentity(binding_cross_destination,
                                    binding_cross_destination_after) &&
            binding_cross_destination_after.device == binding_cross_identity.device &&
            binding_cross_destination_after.inode == binding_cross_identity.inode &&
            has_rename_recovery_artifact(binding_cross_a_dir) == false,
        "a recorded destination binding retires a cross-directory duplicate temp and its "
        "binding while preserving the destination");
  std::filesystem::remove_all(binding_cross_a_dir);
  std::filesystem::remove_all(binding_cross_b_dir);

  const auto binding_mismatch_a_dir = mount_root / "utimes-binding-mismatch-a";
  const auto binding_mismatch_b_dir = mount_root / "utimes-binding-mismatch-b";
  std::filesystem::create_directories(binding_mismatch_a_dir);
  std::filesystem::create_directories(binding_mismatch_b_dir);
  const std::string binding_mismatch_name =
      ".kyty-rename-noreplace-1112131415161718191a1b1c1d1e1f20.meta.tmp-fallback";
  const auto binding_mismatch_temp = binding_mismatch_a_dir / binding_mismatch_name;
  const auto binding_mismatch_binding =
      Common::PathFromUtf8(Common::PathToString(binding_mismatch_temp) + ".dest");
  const auto binding_mismatch_destination =
      binding_mismatch_b_dir / "foreign-destination.dat";
  Common::File binding_mismatch_file;
  Common::File binding_mismatch_binding_file;
  Common::File binding_mismatch_foreign_file;
  Check(binding_mismatch_file.Create(binding_mismatch_temp) &&
            binding_mismatch_binding_file.Create(binding_mismatch_binding) &&
            binding_mismatch_foreign_file.Create(binding_mismatch_destination),
        "create mismatched binding recovery fixtures");
  uint32_t binding_mismatch_written = 0;
  binding_mismatch_file.Write("temp", 4, &binding_mismatch_written);
  binding_mismatch_file.Close();
  binding_mismatch_foreign_file.Write("other", 5, &binding_mismatch_written);
  binding_mismatch_foreign_file.Close();
  const std::string binding_mismatch_contents =
      Common::PathToString(binding_mismatch_destination);
  binding_mismatch_binding_file.Write(binding_mismatch_contents.data(),
                                      static_cast<uint32_t>(binding_mismatch_contents.size()),
                                      &binding_mismatch_written);
  binding_mismatch_binding_file.Close();
  sys_file_identity_t binding_mismatch_identity {};
  sys_file_identity_t binding_mismatch_destination_identity {};
  const bool          binding_mismatch_ready =
      SysFileGetEntryIdentity(binding_mismatch_temp, binding_mismatch_identity) &&
      SysFileGetEntryIdentity(binding_mismatch_destination,
                              binding_mismatch_destination_identity);
  Check(binding_mismatch_ready &&
            FileSystem::KernelOpen("/savedata0/utimes-binding-mismatch-a/created.dat",
                                   0x202, 0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(binding_mismatch_a_dir / "created.dat") &&
            std::filesystem::is_regular_file(binding_mismatch_temp) &&
            std::filesystem::file_size(binding_mismatch_temp) == 4 &&
            std::filesystem::is_regular_file(binding_mismatch_binding) &&
            std::filesystem::is_regular_file(binding_mismatch_destination) &&
            std::filesystem::file_size(binding_mismatch_destination) == 5,
        "a binding whose destination identity differs preserves temp, binding and "
        "destination and blocks mutation");
  sys_file_identity_t binding_mismatch_temp_after {};
  sys_file_identity_t binding_mismatch_destination_after {};
  Check(SysFileGetEntryIdentity(binding_mismatch_temp, binding_mismatch_temp_after) &&
            binding_mismatch_temp_after.device == binding_mismatch_identity.device &&
            binding_mismatch_temp_after.inode == binding_mismatch_identity.inode &&
            SysFileGetEntryIdentity(binding_mismatch_destination,
                                    binding_mismatch_destination_after) &&
            binding_mismatch_destination_after.device ==
                binding_mismatch_destination_identity.device &&
            binding_mismatch_destination_after.inode ==
                binding_mismatch_destination_identity.inode,
        "mismatched binding leaves temp, binding and foreign destination identities intact");
  std::filesystem::remove(binding_mismatch_destination);
  Check(FileSystem::KernelOpen("/savedata0/utimes-binding-mismatch-a/created.dat", 0x202,
                               0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(binding_mismatch_a_dir / "created.dat") &&
            std::filesystem::is_regular_file(binding_mismatch_temp) &&
            std::filesystem::is_regular_file(binding_mismatch_binding),
        "a binding whose destination is missing preserves temp and binding and blocks "
        "mutation");
  std::filesystem::remove_all(binding_mismatch_a_dir);
  std::filesystem::remove_all(binding_mismatch_b_dir);

  const auto binding_orphan_dir = mount_root / "utimes-binding-orphan";
  std::filesystem::create_directories(binding_orphan_dir);
  const auto binding_orphan =
      binding_orphan_dir /
      ".kyty-rename-noreplace-2122232425262728292a2b2c2d2e2f30.meta.tmp-fallback.dest";
  Common::File binding_orphan_file;
  Check(binding_orphan_file.Create(binding_orphan),
        "create orphan destination binding fixture");
  const std::string binding_orphan_contents =
      Common::PathToString(binding_orphan_dir / "destination.dat");
  uint32_t binding_orphan_written = 0;
  binding_orphan_file.Write(binding_orphan_contents.data(),
                            static_cast<uint32_t>(binding_orphan_contents.size()),
                            &binding_orphan_written);
  binding_orphan_file.Close();
  {
    Common::File unrelated;
    Check(unrelated.Create(binding_orphan_dir / "unrelated.dat"),
          "create orphan binding mutation target");
    unrelated.Close();
  }
  Check(FileSystem::KernelRename("/savedata0/utimes-binding-orphan/unrelated.dat",
                                 "/savedata0/utimes-binding-orphan/renamed.dat") == OK &&
            std::filesystem::is_regular_file(binding_orphan_dir / "renamed.dat") &&
            !std::filesystem::exists(binding_orphan_dir / "unrelated.dat") &&
            !std::filesystem::exists(binding_orphan) &&
            has_rename_recovery_artifact(binding_orphan_dir) == false,
        "recovery retires an orphan valid destination binding whose temp is gone");
  std::filesystem::remove_all(binding_orphan_dir);

  // A binding left after its temp disappeared is removed by rmdir reconciliation so the
  // directory can be removed; the bound destination (still present) is untouched.
  const auto binding_orphan_rmdir_dir = mount_root / "utimes-binding-orphan-rmdir";
  std::filesystem::create_directories(binding_orphan_rmdir_dir / "child");
  const auto binding_orphan_rmdir =
      binding_orphan_rmdir_dir / "child" /
      ".kyty-rename-noreplace-3132333435363738393a3b3c3d3e3f40.meta.tmp-fallback.dest";
  const auto binding_orphan_rmdir_bound = binding_orphan_rmdir_dir / "bound.dat";
  Common::File binding_orphan_rmdir_file;
  Common::File binding_orphan_rmdir_bound_file;
  Check(binding_orphan_rmdir_file.Create(binding_orphan_rmdir) &&
            binding_orphan_rmdir_bound_file.Create(binding_orphan_rmdir_bound),
        "create orphan binding rmdir fixtures");
  binding_orphan_rmdir_bound_file.Close();
  const std::string binding_orphan_rmdir_contents =
      Common::PathToString(binding_orphan_rmdir_bound);
  uint32_t binding_orphan_rmdir_written = 0;
  binding_orphan_rmdir_file.Write(binding_orphan_rmdir_contents.data(),
                                  static_cast<uint32_t>(binding_orphan_rmdir_contents.size()),
                                  &binding_orphan_rmdir_written);
  binding_orphan_rmdir_file.Close();
  Check(std::filesystem::is_regular_file(binding_orphan_rmdir_dir / "child" /
                                             ".kyty-rename-noreplace-"
                                             "3132333435363738393a3b3c3d3e3f40.meta.tmp-fallback"
                                             ".dest") &&
            FileSystem::KernelRmdir("/savedata0/utimes-binding-orphan-rmdir/child") == OK &&
            !std::filesystem::exists(binding_orphan_rmdir_dir / "child") &&
            !std::filesystem::exists(binding_orphan_rmdir) &&
            std::filesystem::is_regular_file(binding_orphan_rmdir_bound),
        "rmdir retires an orphan valid binding inside the target and preserves its destination");
  std::filesystem::remove_all(binding_orphan_rmdir_dir);

  // An orphan binding with invalid/foreign contents is not authenticated as ours: it is left
  // untouched (like any other hidden temp name) and does not block mutation.
  const auto binding_foreign_dir = mount_root / "utimes-binding-foreign";
  std::filesystem::create_directories(binding_foreign_dir);
  const auto binding_foreign =
      binding_foreign_dir /
      ".kyty-rename-noreplace-4142434445464748494a4b4c4d4e4f50.meta.tmp-fallback.dest";
  Common::File binding_foreign_file;
  Check(binding_foreign_file.Create(binding_foreign),
        "create foreign orphan binding fixture");
  const std::string binding_foreign_contents = "relative/not-a-valid-binding";
  uint32_t binding_foreign_written = 0;
  binding_foreign_file.Write(binding_foreign_contents.data(),
                             static_cast<uint32_t>(binding_foreign_contents.size()),
                             &binding_foreign_written);
  binding_foreign_file.Close();
  {
    Common::File unrelated;
    Check(unrelated.Create(binding_foreign_dir / "unrelated.dat"),
          "create foreign orphan binding mutation target");
    unrelated.Close();
  }
  Check(FileSystem::KernelRename("/savedata0/utimes-binding-foreign/unrelated.dat",
                                 "/savedata0/utimes-binding-foreign/renamed.dat") == OK &&
            std::filesystem::is_regular_file(binding_foreign_dir / "renamed.dat") &&
            std::filesystem::is_regular_file(binding_foreign) &&
            std::filesystem::file_size(binding_foreign) == binding_foreign_contents.size(),
        "a foreign orphan binding with invalid contents is preserved and does not block "
        "mutation");
  std::filesystem::remove_all(binding_foreign_dir);

  // A stale binding to a different destination does not block replay when the temp's other
  // hard link is a restored source name in the same directory: the duplicate temp and its
  // binding are retired while the restored source and the bound destination are preserved.
  {
    const auto stale_same_dir = mount_root / "utimes-binding-stale-same-dir";
    const auto stale_bound_dir = mount_root / "utimes-binding-stale-bound";
    std::filesystem::create_directories(stale_same_dir);
    std::filesystem::create_directories(stale_bound_dir);
    const auto stale_temp =
        stale_same_dir /
        ".kyty-rename-noreplace-5152535455565758595a5b5c5d5e5f60.meta.tmp-fallback";
    const auto stale_binding =
        Common::PathFromUtf8(Common::PathToString(stale_temp) + ".dest");
    const auto stale_source = stale_same_dir / "source";
    const auto stale_bound = stale_bound_dir / "destination.dat";
    Common::File stale_file;
    Common::File stale_bound_file;
    Check(stale_file.Create(stale_temp) && stale_bound_file.Create(stale_bound),
          "create stale-binding same-directory replay fixtures");
    uint32_t stale_written = 0;
    stale_file.Write("restored", 8, &stale_written);
    stale_file.Close();
    stale_bound_file.Write("other", 5, &stale_written);
    stale_bound_file.Close();
    std::error_code stale_link_error;
    std::filesystem::create_hard_link(stale_temp, stale_source, stale_link_error);
    const std::string stale_contents = Common::PathToString(stale_bound);
    Common::File stale_binding_file;
    Check(stale_binding_file.Create(stale_binding),
          "create stale-binding sidecar fixture");
    stale_binding_file.Write(stale_contents.data(),
                             static_cast<uint32_t>(stale_contents.size()),
                             &stale_written);
    stale_binding_file.Close();
    sys_file_identity_t stale_temp_identity {};
    sys_file_identity_t stale_bound_identity {};
    const bool stale_ready =
        !stale_link_error &&
        SysFileGetEntryIdentity(stale_temp, stale_temp_identity) &&
        SysFileGetEntryIdentity(stale_bound, stale_bound_identity);
    const int stale_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-binding-stale-same-dir/created.dat", 0x202, 0666);
    sys_file_identity_t stale_source_after {};
    sys_file_identity_t stale_bound_after {};
    Check(stale_ready && stale_fd >= 3 && FileSystem::KernelClose(stale_fd) == OK &&
              !std::filesystem::exists(stale_temp) &&
              !std::filesystem::exists(stale_binding) &&
              std::filesystem::is_regular_file(stale_source) &&
              std::filesystem::file_size(stale_source) == 8 &&
              SysFileGetEntryIdentity(stale_source, stale_source_after) &&
              stale_source_after.device == stale_temp_identity.device &&
              stale_source_after.inode == stale_temp_identity.inode &&
              std::filesystem::is_regular_file(stale_bound) &&
              std::filesystem::file_size(stale_bound) == 5 &&
              SysFileGetEntryIdentity(stale_bound, stale_bound_after) &&
              stale_bound_after.device == stale_bound_identity.device &&
              stale_bound_after.inode == stale_bound_identity.inode &&
              std::filesystem::is_regular_file(stale_same_dir / "created.dat") &&
              has_rename_recovery_artifact(stale_same_dir) == false,
          "replay retires a temp with a stale binding when its restored source shares the "
          "same directory, preserving source and destination");
    std::filesystem::remove_all(stale_same_dir);
    std::filesystem::remove_all(stale_bound_dir);
  }

  // An orphan binding whose bound destination lies outside any writable mount is preserved
  // without reporting an unresolved record, so unrelated source-directory mutations proceed.
  {
    const auto orphan_unauth_dir = mount_root / "utimes-binding-orphan-unauth";
    std::filesystem::create_directories(orphan_unauth_dir);
    const auto orphan_unauth_binding =
        orphan_unauth_dir /
        ".kyty-rename-noreplace-6162636465666768696a6b6c6d6e6f70.meta.tmp-fallback.dest";
    const auto orphan_unauth_outside =
        mount_root.parent_path() /
        ("utimes-binding-orphan-unauth-outside-" +
         Common::PathToString(mount_root.filename()) + ".dat");
    {
      Common::File outside_file;
      Check(outside_file.Create(orphan_unauth_outside),
            "create orphan unauthorized-binding outside fixture");
      outside_file.Close();
    }
    const std::string orphan_unauth_contents =
        Common::PathToString(orphan_unauth_outside);
    Common::File orphan_unauth_file;
    Check(orphan_unauth_file.Create(orphan_unauth_binding),
          "create orphan unauthorized binding fixture");
    uint32_t orphan_unauth_written = 0;
    orphan_unauth_file.Write(orphan_unauth_contents.data(),
                             static_cast<uint32_t>(orphan_unauth_contents.size()),
                             &orphan_unauth_written);
    orphan_unauth_file.Close();
    {
      Common::File unrelated;
      Check(unrelated.Create(orphan_unauth_dir / "unrelated.dat"),
            "create orphan unauthorized binding mutation target");
      unrelated.Close();
    }
    Check(FileSystem::KernelRename("/savedata0/utimes-binding-orphan-unauth/unrelated.dat",
                                   "/savedata0/utimes-binding-orphan-unauth/renamed.dat") ==
              OK &&
              std::filesystem::is_regular_file(orphan_unauth_dir / "renamed.dat") &&
              !std::filesystem::exists(orphan_unauth_dir / "unrelated.dat") &&
              std::filesystem::is_regular_file(orphan_unauth_binding) &&
              std::filesystem::is_regular_file(orphan_unauth_outside),
          "an orphan binding to an unauthorized destination is preserved without blocking "
          "unrelated mutations");
    std::filesystem::remove_all(orphan_unauth_dir);
    std::filesystem::remove(orphan_unauth_outside);
  }

  const auto stale_device_recovery_dir = mount_root / "utimes-stale-device-recovery";
  Check(create_interrupted_rename_fixture(stale_device_recovery_dir,
                                          "stale-device-restored.dat", "staged", {}, {}, true,
                                          {}, uint64_t {900001}, uint64_t {900001},
                                          uint64_t {900001}),
        "create stale-device directory-identity recovery fixture");
  const auto stale_device_destination =
      stale_device_recovery_dir / "stale-device-restored.dat";
  Check(FileSystem::KernelStat("/savedata0/utimes-stale-device-recovery/"
                               "stale-device-restored.dat",
                               &recovered_stat) == OK &&
            std::filesystem::is_regular_file(stale_device_destination) &&
            std::filesystem::file_size(stale_device_destination) == 1 &&
            !std::filesystem::exists(stale_device_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(stale_device_recovery_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(stale_device_recovery_dir) == false,
        "a record whose changed directory device matches its recorded directory inode "
        "translates stale device numbers and restores the backup");
  std::filesystem::remove_all(stale_device_recovery_dir);

  const auto stale_device_mismatch_dir = mount_root / "utimes-stale-device-mismatch";
  Check(create_interrupted_rename_fixture(stale_device_mismatch_dir,
                                          "stale-device-unresolved.dat", "staged", {}, {},
                                          true, {}, uint64_t {900002}, uint64_t {900002},
                                          uint64_t {900002}, uint64_t {900002}),
        "create stale-device directory-identity mismatch fixture");
  Check(FileSystem::KernelStat("/savedata0/utimes-stale-device-mismatch/"
                               "stale-device-unresolved.dat",
                               &recovered_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(stale_device_mismatch_dir /
                                     "stale-device-unresolved.dat") &&
            std::filesystem::is_regular_file(stale_device_mismatch_dir / ".kyty-rename-0") &&
            std::filesystem::is_regular_file(stale_device_mismatch_dir /
                                             ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(stale_device_mismatch_dir) == true,
        "a record whose current directory inode differs from the recorded directory inode "
        "never translates devices and stays unresolved");
  std::filesystem::remove_all(stale_device_mismatch_dir);

#ifndef _WIN32
  {
    const auto symlink_device_target = mount_root / "utimes-symlink-device-target";
    const auto symlink_device_root = mount_root / "utimes-symlink-device-root";
    std::filesystem::create_directories(symlink_device_target);
    std::error_code symlink_device_error;
    std::filesystem::create_directory_symlink(symlink_device_target, symlink_device_root,
                                              symlink_device_error);
    Check(!symlink_device_error, "create symlink-backed mount root fixture");
    if (!symlink_device_error) {
      sys_file_identity_t real_dir_identity {};
      Check(SysFileGetIdentity(symlink_device_root, real_dir_identity),
            "read symlink-backed mount root real directory identity");
      Check(create_interrupted_rename_fixture(
                symlink_device_target, "symlink-restored.dat", "staged", {}, {}, true, {},
                uint64_t {900003}, uint64_t {900003}, uint64_t {900003},
                real_dir_identity.inode),
            "create symlink-backed stale-device directory-identity fixture");
      Common::File symlink_unrelated;
      Check(symlink_unrelated.Create(symlink_device_target / "unrelated.dat"),
            "create symlink-backed mount root unrelated target");
      symlink_unrelated.Close();
      FileSystem::Mount(symlink_device_root, "/utimessymlinkdevice");
      const auto symlink_device_destination =
          symlink_device_target / "symlink-restored.dat";
      Check(FileSystem::KernelUnlink("/utimessymlinkdevice/unrelated.dat") == OK &&
                !std::filesystem::exists(symlink_device_target / "unrelated.dat") &&
                std::filesystem::is_regular_file(symlink_device_destination) &&
                std::filesystem::file_size(symlink_device_destination) == 1 &&
                !std::filesystem::exists(symlink_device_target / ".kyty-rename-0") &&
                !std::filesystem::exists(symlink_device_target / ".kyty-rename-0.meta") &&
                has_rename_recovery_artifact(symlink_device_target) == false,
            "a symlink-backed mount root replays a stale-device record using the real "
            "directory identity");
      FileSystem::Umount("/utimessymlinkdevice");
    }
    std::filesystem::remove_all(symlink_device_root);
    std::filesystem::remove_all(symlink_device_target);
  }
#endif

  const auto rmdir_unresolved_parent_dir =
      mount_root / "utimes-rmdir-unresolved-parent";
  const auto rmdir_unresolved_target = rmdir_unresolved_parent_dir / "destination.dat";
  Check(create_interrupted_rename_fixture(rmdir_unresolved_parent_dir, "destination.dat",
                                          "installing"),
        "create rmdir unresolved-parent recovery fixture");
  std::filesystem::create_directories(rmdir_unresolved_target);
  std::filesystem::remove(rmdir_unresolved_parent_dir / "source");
  Check(FileSystem::KernelRmdir("/savedata0/utimes-rmdir-unresolved-parent/destination.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_directory(rmdir_unresolved_target) &&
            std::filesystem::is_regular_file(rmdir_unresolved_parent_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::exists(rmdir_unresolved_parent_dir /
                                    ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(rmdir_unresolved_parent_dir) == true,
        "rmdir refuses an empty directory at an unresolved installing destination and keeps "
        "it intact");
  std::filesystem::remove_all(rmdir_unresolved_parent_dir);

  const auto rmdir_sole_temp_child_dir = mount_root / "utimes-rmdir-sole-temp-child";
  const auto rmdir_sole_temp_target = rmdir_sole_temp_child_dir / "child";
  std::filesystem::create_directories(rmdir_sole_temp_target);
  const std::string rmdir_sole_temp_name =
      ".kyty-rename-noreplace-00112233445566778899aabbccddeeff.meta.tmp-fallback";
  const auto rmdir_sole_temp_path = rmdir_sole_temp_target / rmdir_sole_temp_name;
  Common::File rmdir_sole_temp_file;
  Check(rmdir_sole_temp_file.Create(rmdir_sole_temp_path),
        "create sole-link no-replace temp inside rmdir target");
  rmdir_sole_temp_file.Close();
  Check(FileSystem::KernelRmdir("/savedata0/utimes-rmdir-sole-temp-child/child") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_directory(rmdir_sole_temp_target) &&
            std::filesystem::is_regular_file(rmdir_sole_temp_path),
        "rmdir refuses a directory containing an unresolved sole-link no-replace temp");
  std::filesystem::remove_all(rmdir_sole_temp_child_dir);

  const auto rmdir_clean_dir = mount_root / "utimes-rmdir-clean";
  std::filesystem::create_directories(rmdir_clean_dir / "child");
  Check(FileSystem::KernelRmdir("/savedata0/utimes-rmdir-clean/child") == OK &&
            !std::filesystem::exists(rmdir_clean_dir / "child") &&
            std::filesystem::is_directory(rmdir_clean_dir),
        "rmdir still removes a clean directory with no unresolved recovery evidence");
  std::filesystem::remove_all(rmdir_clean_dir);

  const auto installing_successor_recovery_dir =
      mount_root / "utimes-installing-successor-recovery";
  Check(create_interrupted_rename_fixture(installing_successor_recovery_dir,
                                          "successor-installing.dat", "installing"),
        "create installing-state mismatched-successor recovery fixture");
  const auto installing_successor_destination =
      installing_successor_recovery_dir / "successor-installing.dat";
  Common::File installing_successor_file;
  Check(installing_successor_file.Create(installing_successor_destination),
        "create mismatched-successor destination fixture");
  uint32_t installing_successor_written = 0;
  installing_successor_file.Write("successor", 9, &installing_successor_written);
  installing_successor_file.Close();
  sys_file_identity_t installing_successor_identity {};
  const bool installing_successor_identity_known =
      SysFileGetEntryIdentity(installing_successor_destination,
                              installing_successor_identity);
  std::filesystem::remove(installing_successor_recovery_dir / "source");
  sys_file_identity_t installing_successor_after {};
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-installing-successor-recovery/"
            "successor-installing.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(installing_successor_destination) &&
            std::filesystem::file_size(installing_successor_destination) == 9 &&
            SysFileGetEntryIdentity(installing_successor_destination,
                                    installing_successor_after) &&
            installing_successor_identity_known &&
            installing_successor_after.device == installing_successor_identity.device &&
            installing_successor_after.inode == installing_successor_identity.inode &&
            has_quarantine_artifact(installing_successor_recovery_dir) == false &&
            !std::filesystem::exists(installing_successor_recovery_dir / "source") &&
            std::filesystem::is_regular_file(
                installing_successor_recovery_dir / ".kyty-rename-0") &&
            std::filesystem::exists(
                installing_successor_recovery_dir / ".kyty-rename-0.meta"),
        "installing recovery leaves a mismatched successor destination untouched and retains "
        "backup and metadata");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-installing-successor-recovery/"
            "successor-installing.dat",
            &recovered_stat) == OK &&
            has_quarantine_artifact(installing_successor_recovery_dir) == false &&
            std::filesystem::is_regular_file(installing_successor_destination) &&
            std::filesystem::file_size(installing_successor_destination) == 9 &&
            std::filesystem::exists(
                installing_successor_recovery_dir / ".kyty-rename-0.meta"),
        "repeated recovery still leaves the foreign successor in place without creating a "
        "hidden quarantine entry");
  std::filesystem::remove_all(installing_successor_recovery_dir);

  const auto backup_mismatch_recovery_dir = mount_root / "utimes-backup-mismatch-recovery";
  Check(create_interrupted_rename_fixture(backup_mismatch_recovery_dir,
                                          "restored-backup-mismatch.dat", "installing", {},
                                          {}, true),
        "create recorded-backup-identity mismatch recovery fixture");
  const auto backup_mismatch_path = backup_mismatch_recovery_dir / ".kyty-rename-0";
  const auto backup_mismatch_original =
      backup_mismatch_recovery_dir / "original-backup";
  const auto backup_mismatch_meta = backup_mismatch_recovery_dir / ".kyty-rename-0.meta";
  std::error_code backup_mismatch_move_error;
  std::filesystem::rename(backup_mismatch_path, backup_mismatch_original,
                          backup_mismatch_move_error);
  Check(!backup_mismatch_move_error,
        "move original backup aside before substitute creation");
  Common::File backup_mismatch_file;
  Check(backup_mismatch_file.Create(backup_mismatch_path),
        "create substitute backup fixture");
  uint32_t backup_mismatch_written = 0;
  backup_mismatch_file.Write("substitute", 10, &backup_mismatch_written);
  backup_mismatch_file.Close();
  sys_file_identity_t backup_mismatch_original_identity {};
  sys_file_identity_t backup_mismatch_identity {};
  const bool backup_mismatch_identities_known =
      SysFileGetEntryIdentity(backup_mismatch_original,
                              backup_mismatch_original_identity) &&
      SysFileGetEntryIdentity(backup_mismatch_path, backup_mismatch_identity);
  Check(backup_mismatch_identities_known &&
            (backup_mismatch_original_identity.device != backup_mismatch_identity.device ||
             backup_mismatch_original_identity.inode != backup_mismatch_identity.inode),
        "substitute backup has a distinct identity from the original backup");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-backup-mismatch-recovery/restored-backup-mismatch.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            backup_mismatch_identities_known &&
            std::filesystem::is_regular_file(backup_mismatch_path) &&
            std::filesystem::file_size(backup_mismatch_path) == 10 &&
            !std::filesystem::exists(backup_mismatch_recovery_dir /
                                     "restored-backup-mismatch.dat") &&
            std::filesystem::exists(backup_mismatch_meta),
        "recovery retains a substituted backup when its identity differs from the record");
  std::filesystem::remove_all(backup_mismatch_recovery_dir);

  const auto backup_match_recovery_dir = mount_root / "utimes-backup-match-recovery";
  Check(create_interrupted_rename_fixture(backup_match_recovery_dir,
                                          "restored-backup-match.dat", "installing", {},
                                          {}, true),
        "create recorded-backup-identity match recovery fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-backup-match-recovery/restored-backup-match.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(backup_match_recovery_dir /
                                             "restored-backup-match.dat") &&
            std::filesystem::file_size(backup_match_recovery_dir /
                                       "restored-backup-match.dat") == 1 &&
            !std::filesystem::exists(backup_match_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(backup_match_recovery_dir / ".kyty-rename-0.meta"),
        "recovery restores the backup when its recorded identity matches");
  std::filesystem::remove_all(backup_match_recovery_dir);

  const auto unknown_identity_recovery_dir =
      mount_root / "utimes-unknown-backup-identity-recovery";
  Check(create_interrupted_rename_fixture(unknown_identity_recovery_dir,
                                          "retained-unknown-backup.dat", "staged", {}, {},
                                          false),
        "create unknown-backup-identity recovery fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-unknown-backup-identity-recovery/"
            "retained-unknown-backup.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_regular_file(
                unknown_identity_recovery_dir / ".kyty-rename-0") &&
            std::filesystem::exists(
                unknown_identity_recovery_dir / ".kyty-rename-0.meta") &&
            !std::filesystem::exists(
                unknown_identity_recovery_dir / "retained-unknown-backup.dat"),
        "recovery leaves a backup with unknown identity and its metadata untouched");
  std::filesystem::remove_all(unknown_identity_recovery_dir);

  const auto hard_link_staging_dir = mount_root / "utimes-staged-hard-link-fallback";
  Check(create_interrupted_rename_fixture(hard_link_staging_dir, "destination.dat",
                                          "staged"),
        "create interrupted hard-link staging fixture");
  std::error_code hard_link_staging_error;
  std::filesystem::create_hard_link(hard_link_staging_dir / ".kyty-rename-0",
                                    hard_link_staging_dir / "destination.dat",
                                    hard_link_staging_error);
  {
    Common::File mutation_target;
    Check(!hard_link_staging_error &&
              mutation_target.Create(hard_link_staging_dir / "unrelated.dat"),
          "link destination to the recorded backup inode and create mutation target");
    mutation_target.Close();
  }
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-staged-hard-link-fallback/unrelated.dat",
            "/savedata0/utimes-staged-hard-link-fallback/renamed.dat") == OK &&
            std::filesystem::is_regular_file(hard_link_staging_dir / "destination.dat") &&
            std::filesystem::file_size(hard_link_staging_dir / "destination.dat") == 1 &&
            std::filesystem::is_regular_file(hard_link_staging_dir / "source") &&
            std::filesystem::file_size(hard_link_staging_dir / "source") == 0 &&
            std::filesystem::is_regular_file(hard_link_staging_dir / "renamed.dat") &&
            !std::filesystem::exists(hard_link_staging_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(hard_link_staging_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(hard_link_staging_dir) == false,
        "staged recovery cancels an interrupted hard-link staging move and preserves "
        "destination and source");
  std::filesystem::remove_all(hard_link_staging_dir);

  const auto hard_link_claimed_dir = mount_root / "utimes-staged-hard-link-claimed";
  const std::string hard_link_claimed_name = ".kyty-rename-0.meta.tmp-retire-9";
  Check(create_interrupted_rename_fixture(hard_link_claimed_dir, "destination.dat",
                                          "staged", {}, {}, true,
                                          hard_link_claimed_name),
        "create interrupted claimed hard-link staging fixture");
  std::error_code hard_link_claimed_error;
  std::filesystem::create_hard_link(hard_link_claimed_dir / hard_link_claimed_name,
                                    hard_link_claimed_dir / "destination.dat",
                                    hard_link_claimed_error);
  {
    Common::File mutation_target;
    Check(!hard_link_claimed_error &&
              mutation_target.Create(hard_link_claimed_dir / "unrelated.dat"),
          "link destination to the recorded claimed backup inode and create mutation target");
    mutation_target.Close();
  }
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-staged-hard-link-claimed/unrelated.dat",
            "/savedata0/utimes-staged-hard-link-claimed/renamed.dat") == OK &&
            std::filesystem::is_regular_file(hard_link_claimed_dir / "destination.dat") &&
            std::filesystem::file_size(hard_link_claimed_dir / "destination.dat") == 1 &&
            std::filesystem::is_regular_file(hard_link_claimed_dir / "source") &&
            !std::filesystem::exists(hard_link_claimed_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(hard_link_claimed_dir / hard_link_claimed_name) &&
            !std::filesystem::exists(hard_link_claimed_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(hard_link_claimed_dir) == false,
        "staged recovery cancels an interrupted claimed hard-link staging move and preserves "
        "destination and source");
  std::filesystem::remove_all(hard_link_claimed_dir);

  const auto hard_link_installing_dir =
      mount_root / "utimes-installing-hard-link-fallback";
  Check(create_interrupted_rename_fixture(hard_link_installing_dir, "destination.dat",
                                          "installing"),
        "create interrupted hard-link installing fixture");
  std::error_code hard_link_installing_error;
  std::filesystem::create_hard_link(hard_link_installing_dir / ".kyty-rename-0",
                                    hard_link_installing_dir / "destination.dat",
                                    hard_link_installing_error);
  sys_file_identity_t hard_link_installing_identity {};
  const bool hard_link_installing_identity_known =
      !hard_link_installing_error &&
      SysFileGetEntryIdentity(hard_link_installing_dir / "destination.dat",
                              hard_link_installing_identity);
  {
    Common::File mutation_target;
    Check(!hard_link_installing_error &&
              mutation_target.Create(hard_link_installing_dir / "unrelated.dat"),
          "link destination to the recorded backup inode and create mutation target");
    mutation_target.Close();
  }
  sys_file_identity_t hard_link_installing_after {};
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-installing-hard-link-fallback/unrelated.dat",
            "/savedata0/utimes-installing-hard-link-fallback/renamed.dat") == OK &&
            std::filesystem::is_regular_file(
                hard_link_installing_dir / "destination.dat") &&
            std::filesystem::file_size(hard_link_installing_dir / "destination.dat") == 1 &&
            SysFileGetEntryIdentity(hard_link_installing_dir / "destination.dat",
                                    hard_link_installing_after) &&
            hard_link_installing_identity_known &&
            hard_link_installing_after.device == hard_link_installing_identity.device &&
            hard_link_installing_after.inode == hard_link_installing_identity.inode &&
            std::filesystem::is_regular_file(hard_link_installing_dir / "source") &&
            std::filesystem::file_size(hard_link_installing_dir / "source") == 0 &&
            std::filesystem::is_regular_file(hard_link_installing_dir / "renamed.dat") &&
            !std::filesystem::exists(hard_link_installing_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(hard_link_installing_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(hard_link_installing_dir) == false,
        "installing recovery cancels an interrupted hard-link restore and preserves "
        "destination and source");
  std::filesystem::remove_all(hard_link_installing_dir);

  const auto hard_link_installing_claimed_dir =
      mount_root / "utimes-installing-hard-link-claimed";
  const std::string hard_link_installing_claimed_name =
      ".kyty-rename-0.meta.tmp-retire-10";
  Check(create_interrupted_rename_fixture(hard_link_installing_claimed_dir,
                                          "destination.dat", "installing", {}, {}, true,
                                          hard_link_installing_claimed_name),
        "create interrupted claimed hard-link installing fixture");
  std::error_code hard_link_installing_claimed_error;
  std::filesystem::create_hard_link(hard_link_installing_claimed_dir /
                                        hard_link_installing_claimed_name,
                                    hard_link_installing_claimed_dir / "destination.dat",
                                    hard_link_installing_claimed_error);
  {
    Common::File mutation_target;
    Check(!hard_link_installing_claimed_error &&
              mutation_target.Create(hard_link_installing_claimed_dir / "unrelated.dat"),
          "link destination to the recorded claimed backup inode and create mutation "
          "target");
    mutation_target.Close();
  }
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-installing-hard-link-claimed/unrelated.dat",
            "/savedata0/utimes-installing-hard-link-claimed/renamed.dat") == OK &&
            std::filesystem::is_regular_file(
                hard_link_installing_claimed_dir / "destination.dat") &&
            std::filesystem::file_size(
                hard_link_installing_claimed_dir / "destination.dat") == 1 &&
            std::filesystem::is_regular_file(hard_link_installing_claimed_dir / "source") &&
            !std::filesystem::exists(hard_link_installing_claimed_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(hard_link_installing_claimed_dir /
                                     hard_link_installing_claimed_name) &&
            !std::filesystem::exists(hard_link_installing_claimed_dir /
                                     ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(hard_link_installing_claimed_dir) == false,
        "installing recovery cancels an interrupted claimed hard-link restore and preserves "
        "destination and source");
  std::filesystem::remove_all(hard_link_installing_claimed_dir);

  const auto foreign_staged_dir = mount_root / "utimes-staged-foreign-destination";
  Check(create_interrupted_rename_fixture(foreign_staged_dir, "destination.dat", "staged"),
        "create staged foreign-destination fixture");
  {
    Common::File foreign_destination;
    Check(foreign_destination.Create(foreign_staged_dir / "destination.dat"),
          "create foreign destination entry");
    uint32_t written = 0;
    foreign_destination.Write("foreign", 7, &written);
    foreign_destination.Close();
  }
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-staged-foreign-destination/destination.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(foreign_staged_dir / "destination.dat") &&
            std::filesystem::file_size(foreign_staged_dir / "destination.dat") == 7 &&
            std::filesystem::is_regular_file(foreign_staged_dir / ".kyty-rename-0") &&
            std::filesystem::file_size(foreign_staged_dir / ".kyty-rename-0") == 1 &&
            std::filesystem::is_regular_file(foreign_staged_dir / "source") &&
            std::filesystem::exists(foreign_staged_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(foreign_staged_dir) == true,
        "staged recovery leaves a foreign destination unresolved and preserves backup and "
        "metadata");
  Check(FileSystem::KernelUnlink(
            "/savedata0/utimes-staged-foreign-destination/destination.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_regular_file(foreign_staged_dir / "destination.dat") &&
            std::filesystem::file_size(foreign_staged_dir / "destination.dat") == 7 &&
            std::filesystem::is_regular_file(foreign_staged_dir / ".kyty-rename-0") &&
            std::filesystem::file_size(foreign_staged_dir / ".kyty-rename-0") == 1 &&
            std::filesystem::is_regular_file(foreign_staged_dir / "source") &&
            std::filesystem::exists(foreign_staged_dir / ".kyty-rename-0.meta"),
        "mutation returns EIO while a staged record with a foreign destination stays "
        "unresolved");
  std::filesystem::remove_all(foreign_staged_dir);

  const auto claimed_recovery_dir = mount_root / "utimes-claimed-recovery";
  const std::string claimed_backup_name = ".kyty-rename-0.meta.tmp-retire-7";
  Check(create_interrupted_rename_fixture(claimed_recovery_dir, "restored-from-claim.dat",
                                          "staged", {}, {}, true, claimed_backup_name),
        "create interrupted claimed-backup recovery fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-recovery/restored-from-claim.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(claimed_recovery_dir /
                                             "restored-from-claim.dat") &&
            std::filesystem::file_size(claimed_recovery_dir /
                                       "restored-from-claim.dat") == 1 &&
            !std::filesystem::exists(claimed_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(claimed_recovery_dir / claimed_backup_name) &&
            !std::filesystem::exists(claimed_recovery_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(claimed_recovery_dir) == false,
        "recovery restores a backup recorded at an interrupted claim name");
  std::filesystem::remove_all(claimed_recovery_dir);

  const auto claimed_installed_dir = mount_root / "utimes-claimed-installed-recovery";
  Check(create_interrupted_rename_fixture(claimed_installed_dir,
                                          "retired-claimed-installed.dat", "installed", {},
                                          {}, true, claimed_backup_name),
        "create installed-state claimed-backup recovery fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-installed-recovery/retired-claimed-installed.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(claimed_installed_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(claimed_installed_dir / claimed_backup_name) &&
            !std::filesystem::exists(claimed_installed_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(claimed_installed_dir) == false,
        "installed recovery retires a backup recorded at an interrupted claim name");
  std::filesystem::remove_all(claimed_installed_dir);

  // A link-fallback claim move can retain a private temp whose binding names the recorded
  // claim. Replay must retire that temp (and its binding) while the claim still exists,
  // before the claim and metadata are deleted, so no sole-link temp is left behind.
  {
    const auto claimed_temp_dir = mount_root / "utimes-claimed-retained-temp";
    const std::string claimed_temp_claim = ".kyty-rename-0.meta.tmp-retire-11";
    Check(create_interrupted_rename_fixture(claimed_temp_dir, "destination.dat",
                                            "installed", {}, {}, true, claimed_temp_claim),
          "create installed claimed-backup retained-temp fixture");
    const auto claimed_temp_claim_path = claimed_temp_dir / claimed_temp_claim;
    const auto claimed_temp =
        claimed_temp_dir /
        ".kyty-rename-noreplace-7172737475767778797a7b7c7d7e7f80.meta.tmp-fallback";
    const auto claimed_temp_binding =
        Common::PathFromUtf8(Common::PathToString(claimed_temp) + ".dest");
    std::error_code claimed_temp_link_error;
    std::filesystem::create_hard_link(claimed_temp_claim_path, claimed_temp,
                                      claimed_temp_link_error);
    Common::File claimed_temp_binding_file;
    const std::string claimed_temp_contents = Common::PathToString(claimed_temp_claim_path);
    uint32_t          claimed_temp_written = 0;
    Check(!claimed_temp_link_error &&
              claimed_temp_binding_file.Create(claimed_temp_binding),
          "link retained no-replace temp to the recorded claim and create its binding");
    claimed_temp_binding_file.Write(claimed_temp_contents.data(),
                                    static_cast<uint32_t>(claimed_temp_contents.size()),
                                    &claimed_temp_written);
    claimed_temp_binding_file.Close();
    Check(FileSystem::KernelStat("/savedata0/utimes-claimed-retained-temp/destination.dat",
                                 &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              !std::filesystem::exists(claimed_temp) &&
              !std::filesystem::exists(claimed_temp_binding) &&
              !std::filesystem::exists(claimed_temp_claim_path) &&
              !std::filesystem::exists(claimed_temp_dir / ".kyty-rename-0") &&
              !std::filesystem::exists(claimed_temp_dir / ".kyty-rename-0.meta") &&
              has_rename_recovery_artifact(claimed_temp_dir) == false,
          "replay retires a retained no-replace temp bound to a recorded claim before "
          "deleting the claim and recovery record");
    std::filesystem::remove_all(claimed_temp_dir);
  }

  const auto claimed_mismatch_dir = mount_root / "utimes-claimed-mismatch-recovery";
  const std::string claimed_mismatch_name = ".kyty-rename-0.meta.tmp-retire-3";
  Check(create_interrupted_rename_fixture(claimed_mismatch_dir,
                                          "restored-claimed-mismatch.dat", "installing", {},
                                          {}, true, claimed_mismatch_name),
        "create claimed-backup identity mismatch fixture");
  const auto claimed_mismatch_path = claimed_mismatch_dir / claimed_mismatch_name;
  const auto claimed_mismatch_original = claimed_mismatch_dir / "original-claim-backup";
  std::error_code claimed_mismatch_move_error;
  std::filesystem::rename(claimed_mismatch_path, claimed_mismatch_original,
                          claimed_mismatch_move_error);
  Common::File claimed_mismatch_file;
  Check(!claimed_mismatch_move_error && claimed_mismatch_file.Create(claimed_mismatch_path),
        "create substitute claimed-backup fixture");
  uint32_t claimed_mismatch_written = 0;
  claimed_mismatch_file.Write("substitute", 10, &claimed_mismatch_written);
  claimed_mismatch_file.Close();
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-mismatch-recovery/restored-claimed-mismatch.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_regular_file(claimed_mismatch_dir / ".kyty-rename-0") &&
            std::filesystem::file_size(claimed_mismatch_dir / ".kyty-rename-0") == 10 &&
            !std::filesystem::exists(claimed_mismatch_path) &&
            !std::filesystem::exists(claimed_mismatch_dir /
                                     "restored-claimed-mismatch.dat") &&
            std::filesystem::exists(claimed_mismatch_dir / ".kyty-rename-0.meta"),
        "recovery moves a mismatched claimed backup back to the canonical name and retains "
        "metadata");
  std::filesystem::remove_all(claimed_mismatch_dir);

  const auto claimed_blocked_dir = mount_root / "utimes-claimed-blocked-recovery";
  const std::string claimed_blocked_name = ".kyty-rename-0.meta.tmp-retire-4";
  Check(create_interrupted_rename_fixture(claimed_blocked_dir,
                                          "restored-claimed-blocked.dat", "installing", {},
                                          {}, true, claimed_blocked_name),
        "create blocked claimed-backup identity mismatch fixture");
  const auto claimed_blocked_path = claimed_blocked_dir / claimed_blocked_name;
  const auto claimed_blocked_original = claimed_blocked_dir / "original-blocked-backup";
  std::error_code claimed_blocked_move_error;
  std::filesystem::rename(claimed_blocked_path, claimed_blocked_original,
                          claimed_blocked_move_error);
  Common::File claimed_blocked_file;
  Common::File claimed_blocked_canonical;
  Check(!claimed_blocked_move_error && claimed_blocked_file.Create(claimed_blocked_path) &&
            claimed_blocked_canonical.Create(claimed_blocked_dir / ".kyty-rename-0"),
        "create blocked claimed-backup substitute fixture");
  uint32_t claimed_blocked_written = 0;
  claimed_blocked_file.Write("substitute", 10, &claimed_blocked_written);
  claimed_blocked_file.Close();
  claimed_blocked_canonical.Write("canonical", 9, &claimed_blocked_written);
  claimed_blocked_canonical.Close();
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-blocked-recovery/restored-claimed-blocked.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_regular_file(claimed_blocked_dir / ".kyty-rename-0") &&
            std::filesystem::file_size(claimed_blocked_dir / ".kyty-rename-0") == 9 &&
            std::filesystem::is_regular_file(claimed_blocked_path) &&
            std::filesystem::file_size(claimed_blocked_path) == 10 &&
            std::filesystem::exists(claimed_blocked_dir / ".kyty-rename-0.meta") &&
            !std::filesystem::exists(claimed_blocked_dir / "restored-claimed-blocked.dat"),
        "recovery preserves a mismatched claimed backup when the canonical name is occupied");
  std::filesystem::remove_all(claimed_blocked_dir);

  const auto claimed_canonical_occupied_dir =
      mount_root / "utimes-claimed-canonical-occupied-recovery";
  const std::string claimed_canonical_occupied_name = ".kyty-rename-0.meta.tmp-retire-5";
  Check(create_interrupted_rename_fixture(claimed_canonical_occupied_dir,
                                          "restored-from-occupied-claim.dat", "staged", {},
                                          {}, true, claimed_canonical_occupied_name),
        "create claimed-backup with occupied canonical name fixture");
  Common::File claimed_canonical_foreign;
  Check(claimed_canonical_foreign.Create(claimed_canonical_occupied_dir / ".kyty-rename-0"),
        "create foreign canonical backup entry fixture");
  uint32_t claimed_canonical_written = 0;
  claimed_canonical_foreign.Write("foreign", 7, &claimed_canonical_written);
  claimed_canonical_foreign.Close();
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-canonical-occupied-recovery/"
            "restored-from-occupied-claim.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(claimed_canonical_occupied_dir /
                                             "restored-from-occupied-claim.dat") &&
            std::filesystem::file_size(claimed_canonical_occupied_dir /
                                       "restored-from-occupied-claim.dat") == 1 &&
            !std::filesystem::exists(claimed_canonical_occupied_dir /
                                     claimed_canonical_occupied_name) &&
            std::filesystem::is_regular_file(claimed_canonical_occupied_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::file_size(claimed_canonical_occupied_dir / ".kyty-rename-0") == 7 &&
            !std::filesystem::exists(claimed_canonical_occupied_dir /
                                     ".kyty-rename-0.meta"),
        "recovery selects a recorded matching claim even when a foreign entry occupies the "
        "canonical backup name");
  std::filesystem::remove_all(claimed_canonical_occupied_dir);

  const auto claimed_canonical_installed_dir =
      mount_root / "utimes-claimed-canonical-installed";
  const std::string claimed_canonical_installed_name = ".kyty-rename-0.meta.tmp-retire-8";
  Check(create_interrupted_rename_fixture(claimed_canonical_installed_dir,
                                          "retired-from-occupied-claim.dat", "installed", {},
                                          {}, true, claimed_canonical_installed_name),
        "create installed claimed-backup with occupied canonical name fixture");
  {
    Common::File foreign_canonical;
    Check(foreign_canonical.Create(claimed_canonical_installed_dir / ".kyty-rename-0"),
          "create installed foreign canonical backup entry fixture");
    uint32_t written = 0;
    foreign_canonical.Write("foreign", 7, &written);
    foreign_canonical.Close();
  }
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-canonical-installed/"
            "retired-from-occupied-claim.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(claimed_canonical_installed_dir /
                                     claimed_canonical_installed_name) &&
            std::filesystem::is_regular_file(claimed_canonical_installed_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::file_size(claimed_canonical_installed_dir /
                                       ".kyty-rename-0") == 7 &&
            !std::filesystem::exists(claimed_canonical_installed_dir /
                                     ".kyty-rename-0.meta") &&
            !std::filesystem::exists(claimed_canonical_installed_dir /
                                     "retired-from-occupied-claim.dat"),
        "installed recovery retires a recorded matching claim without touching a foreign "
        "canonical backup entry");
  std::filesystem::remove_all(claimed_canonical_installed_dir);

  const auto claimed_canonical_preferred_dir =
      mount_root / "utimes-claimed-canonical-preferred";
  const std::string claimed_canonical_preferred_claim = ".kyty-rename-0.meta.tmp-retire-6";
  Check(create_interrupted_rename_fixture(claimed_canonical_preferred_dir,
                                          "restored-canonical-preference.dat", "staged"),
        "create canonical-preferred recovery fixture");
  {
    Common::File foreign_claim;
    Check(foreign_claim.Create(claimed_canonical_preferred_dir /
                               claimed_canonical_preferred_claim),
          "create foreign claimed backup entry fixture");
    uint32_t foreign_claim_written = 0;
    foreign_claim.Write("foreign", 7, &foreign_claim_written);
    foreign_claim.Close();
    const auto meta_path = claimed_canonical_preferred_dir / ".kyty-rename-0.meta";
    std::ifstream meta_in(meta_path, std::ios::binary);
    std::string   meta_contents((std::istreambuf_iterator<char>(meta_in)),
                                std::istreambuf_iterator<char>());
    meta_in.close();
    const auto insert_at = meta_contents.find("destination_length=");
    Check(!meta_contents.empty() && insert_at != std::string::npos,
          "read canonical-preferred recovery metadata");
    meta_contents.insert(insert_at, "backup_claim=" + claimed_canonical_preferred_claim + "\n");
    Common::File meta_out;
    Common::File::DeleteFile(meta_path);
    Check(meta_out.Create(meta_path), "rewrite canonical-preferred recovery metadata");
    uint32_t meta_written = 0;
    meta_out.Write(meta_contents.data(), static_cast<uint32_t>(meta_contents.size()),
                   &meta_written);
    meta_out.Close();
  }
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-claimed-canonical-preferred/"
            "restored-canonical-preference.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(claimed_canonical_preferred_dir /
                                             "restored-canonical-preference.dat") &&
            std::filesystem::file_size(claimed_canonical_preferred_dir /
                                       "restored-canonical-preference.dat") == 1 &&
            !std::filesystem::exists(claimed_canonical_preferred_dir /
                                     ".kyty-rename-0") &&
            !std::filesystem::exists(claimed_canonical_preferred_dir /
                                     ".kyty-rename-0.meta") &&
            std::filesystem::is_regular_file(claimed_canonical_preferred_dir /
                                             claimed_canonical_preferred_claim) &&
            std::filesystem::file_size(claimed_canonical_preferred_dir /
                                       claimed_canonical_preferred_claim) == 7,
        "recovery prefers the canonical backup when it matches and leaves a foreign claim "
        "entry untouched");
  std::filesystem::remove_all(claimed_canonical_preferred_dir);

  const auto claimed_duplicate_link_dir =
      mount_root / "utimes-claimed-duplicate-link-recovery";
  const std::string claimed_duplicate_link_name = ".kyty-rename-0.meta.tmp-retire-11";
  Check(create_interrupted_rename_fixture(claimed_duplicate_link_dir,
                                          "restored-from-duplicate-claim.dat", "staged", {},
                                          {}, true, claimed_duplicate_link_name),
        "create duplicate claimed-backup link fixture");
  std::error_code claimed_duplicate_link_error;
  std::filesystem::create_hard_link(claimed_duplicate_link_dir / claimed_duplicate_link_name,
                                    claimed_duplicate_link_dir / ".kyty-rename-0",
                                    claimed_duplicate_link_error);
  sys_file_identity_t claimed_duplicate_backup_identity {};
  sys_file_identity_t claimed_duplicate_canonical_identity {};
  const bool          claimed_duplicate_link_ready =
      !claimed_duplicate_link_error &&
      SysFileGetEntryIdentity(claimed_duplicate_link_dir / claimed_duplicate_link_name,
                              claimed_duplicate_backup_identity) &&
      SysFileGetEntryIdentity(claimed_duplicate_link_dir / ".kyty-rename-0",
                              claimed_duplicate_canonical_identity) &&
      claimed_duplicate_canonical_identity.device ==
          claimed_duplicate_backup_identity.device &&
      claimed_duplicate_canonical_identity.inode ==
          claimed_duplicate_backup_identity.inode;
  {
    Common::File mutation_target;
    Check(claimed_duplicate_link_ready &&
              mutation_target.Create(claimed_duplicate_link_dir / "unrelated.dat"),
          "link canonical backup to recorded claim inode and create mutation target");
    mutation_target.Close();
  }
  sys_file_identity_t claimed_duplicate_destination_identity {};
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-claimed-duplicate-link-recovery/unrelated.dat",
            "/savedata0/utimes-claimed-duplicate-link-recovery/renamed.dat") == OK &&
            std::filesystem::is_regular_file(
                claimed_duplicate_link_dir / "restored-from-duplicate-claim.dat") &&
            std::filesystem::file_size(
                claimed_duplicate_link_dir / "restored-from-duplicate-claim.dat") == 1 &&
            SysFileGetEntryIdentity(
                claimed_duplicate_link_dir / "restored-from-duplicate-claim.dat",
                claimed_duplicate_destination_identity) &&
            claimed_duplicate_destination_identity.device ==
                claimed_duplicate_backup_identity.device &&
            claimed_duplicate_destination_identity.inode ==
                claimed_duplicate_backup_identity.inode &&
            std::filesystem::is_regular_file(claimed_duplicate_link_dir / "source") &&
            std::filesystem::file_size(claimed_duplicate_link_dir / "source") == 0 &&
            !std::filesystem::exists(claimed_duplicate_link_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(claimed_duplicate_link_dir /
                                     claimed_duplicate_link_name) &&
            !std::filesystem::exists(claimed_duplicate_link_dir /
                                     ".kyty-rename-0.meta") &&
            std::filesystem::is_regular_file(claimed_duplicate_link_dir / "renamed.dat") &&
            has_rename_recovery_artifact(claimed_duplicate_link_dir) == false,
        "recovery retires a duplicate canonical backup link and restores the recorded claim "
        "without leaving an orphan");
  std::filesystem::remove_all(claimed_duplicate_link_dir);

  const auto claim_write_failure_dir = mount_root / "utimes-claim-write-failure-recovery";
  Check(create_interrupted_rename_fixture(claim_write_failure_dir,
                                          "blocked-claim-write.dat", "staged"),
        "create claimed-backup metadata write failure fixture");
  bool claim_write_blockers_created = true;
  for (uint32_t attempt = 0; attempt < 1024; ++attempt) {
    Common::File blocker;
    if (!blocker.Create(claim_write_failure_dir /
                        (".kyty-rename-0.meta.tmp-" + std::to_string(attempt)))) {
      claim_write_blockers_created = false;
      break;
    }
  }
  Check(claim_write_blockers_created &&
            FileSystem::KernelStat("/savedata0/utimes-claim-write-failure-recovery/"
                                   "blocked-claim-write.dat",
                                   &recovered_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_regular_file(claim_write_failure_dir / ".kyty-rename-0") &&
            std::filesystem::file_size(claim_write_failure_dir / ".kyty-rename-0") == 1 &&
            !std::filesystem::exists(claim_write_failure_dir / "blocked-claim-write.dat") &&
            std::filesystem::exists(claim_write_failure_dir / ".kyty-rename-0.meta") &&
            !std::filesystem::exists(claim_write_failure_dir /
                                     ".kyty-rename-0.meta.tmp-retire-0"),
        "recovery does not move the backup when the claim location cannot be recorded");
  std::filesystem::remove_all(claim_write_failure_dir);

  const auto unresolved_mutation_dir =
      mount_root / "utimes-mutation-unresolved-evidence";
  Check(create_interrupted_rename_fixture(unresolved_mutation_dir, "ink-blk.dat",
                                          "installing"),
        "create unresolved-evidence mutation fixture");
  const auto unresolved_destination = unresolved_mutation_dir / "ink-blk.dat";
  const auto unresolved_backup = unresolved_mutation_dir / ".kyty-rename-0";
  const auto unresolved_meta = unresolved_mutation_dir / ".kyty-rename-0.meta";
  const auto unresolved_unrelated = unresolved_mutation_dir / "unrelated.dat";
  {
    Common::File unrelated_file;
    Check(unrelated_file.Create(unresolved_unrelated),
          "create unrelated file beside unresolved-evidence record");
    unrelated_file.Close();
  }
  bool unresolved_blockers_created = true;
  for (uint32_t attempt = 0; attempt < 1024; ++attempt) {
    Common::File blocker;
    if (!blocker.Create(unresolved_mutation_dir /
                        (".kyty-rename-0.meta.tmp-" + std::to_string(attempt)))) {
      unresolved_blockers_created = false;
      break;
    }
  }
  Check(unresolved_blockers_created &&
            FileSystem::KernelUnlink(
                "/savedata0/utimes-mutation-unresolved-evidence/ink-blk.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(unresolved_destination) &&
            std::filesystem::is_regular_file(unresolved_backup) &&
            std::filesystem::file_size(unresolved_backup) == 1 &&
            std::filesystem::exists(unresolved_meta),
        "unlink refuses a destination whose unresolved installing record cannot be "
        "reconciled");
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-mutation-unresolved-evidence/ink-blk.dat",
            "/savedata0/utimes-mutation-unresolved-evidence/elsewhere.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            FileSystem::KernelRename(
                "/savedata0/utimes-mutation-unresolved-evidence/unrelated.dat",
                "/savedata0/utimes-mutation-unresolved-evidence/ink-blk.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(unresolved_destination) &&
            !std::filesystem::exists(unresolved_mutation_dir / "elsewhere.dat") &&
            std::filesystem::is_regular_file(unresolved_unrelated) &&
            std::filesystem::is_regular_file(unresolved_backup) &&
            std::filesystem::exists(unresolved_meta),
        "rename refuses to move an unresolved destination or overwrite it with another "
        "entry");
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-mutation-unresolved-evidence/unrelated.dat",
            "/savedata0/utimes-mutation-unresolved-evidence/renamed.dat") == OK &&
            std::filesystem::is_regular_file(unresolved_mutation_dir / "renamed.dat") &&
            !std::filesystem::exists(unresolved_unrelated),
        "rename still moves an unrelated target beside unresolved recovery evidence");
  Check(FileSystem::KernelUnlink(
            "/savedata0/utimes-mutation-unresolved-evidence/renamed.dat") == OK &&
            !std::filesystem::exists(unresolved_mutation_dir / "renamed.dat"),
        "unlink still removes an unrelated target beside unresolved recovery evidence");
  for (uint32_t attempt = 0; attempt < 1024; ++attempt) {
    std::filesystem::remove(unresolved_mutation_dir /
                            (".kyty-rename-0.meta.tmp-" + std::to_string(attempt)));
  }
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-mutation-unresolved-evidence/ink-blk.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(unresolved_destination) &&
            std::filesystem::file_size(unresolved_destination) == 1 &&
            !std::filesystem::exists(unresolved_backup) &&
            !std::filesystem::exists(unresolved_meta),
        "removing the claim blockers lets reconciliation restore the installing "
        "destination");
  std::filesystem::remove_all(unresolved_mutation_dir);

  const auto create_unresolved_dir = mount_root / "utimes-open-mkdir-unresolved";
  Check(create_interrupted_rename_fixture(create_unresolved_dir, "ink-blk.dat",
                                          "installing"),
        "create unresolved-evidence open/mkdir fixture");
  const auto create_unresolved_destination = create_unresolved_dir / "ink-blk.dat";
  const auto create_unresolved_backup = create_unresolved_dir / ".kyty-rename-0";
  const auto create_unresolved_meta = create_unresolved_dir / ".kyty-rename-0.meta";
  const auto create_unresolved_existing = create_unresolved_dir / "unrelated.dat";
  {
    Common::File existing_file;
    Check(existing_file.Create(create_unresolved_existing),
          "create existing file beside unresolved-evidence open/mkdir fixture");
    uint32_t written = 0;
    existing_file.Write("keep", 4, &written);
    existing_file.Close();
  }
  bool create_unresolved_blockers = true;
  for (uint32_t attempt = 0; attempt < 1024; ++attempt) {
    Common::File blocker;
    if (!blocker.Create(create_unresolved_dir /
                        (".kyty-rename-0.meta.tmp-" + std::to_string(attempt)))) {
      create_unresolved_blockers = false;
      break;
    }
  }
  Check(create_unresolved_blockers &&
            FileSystem::KernelOpen(
                "/savedata0/utimes-open-mkdir-unresolved/ink-blk.dat", 0x202, 0666) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            FileSystem::KernelMkdir(
                "/savedata0/utimes-open-mkdir-unresolved/ink-blk.dat", 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(create_unresolved_destination) &&
            std::filesystem::is_regular_file(create_unresolved_backup) &&
            std::filesystem::file_size(create_unresolved_backup) == 1 &&
            std::filesystem::exists(create_unresolved_meta),
        "open with O_CREAT and mkdir refuse a destination with unresolved recovery "
        "evidence");
  const int create_unrelated_fd = FileSystem::KernelOpen(
      "/savedata0/utimes-open-mkdir-unresolved/created.dat", 0x202, 0666);
  Check(create_unrelated_fd >= 3 && FileSystem::KernelClose(create_unrelated_fd) == OK &&
            std::filesystem::is_regular_file(create_unresolved_dir / "created.dat") &&
            std::filesystem::is_regular_file(create_unresolved_backup) &&
            std::filesystem::exists(create_unresolved_meta),
        "open still creates an unrelated file beside unresolved recovery evidence");
  const int create_readonly_fd = FileSystem::KernelOpen(
      "/savedata0/utimes-open-mkdir-unresolved/unrelated.dat", 0, 0);
  Check(create_readonly_fd >= 3 &&
            FileSystem::KernelClose(create_readonly_fd) == OK,
        "read-only open still opens an existing file beside unresolved recovery evidence");
  Check(FileSystem::KernelMkdir(
            "/savedata0/utimes-open-mkdir-unresolved/newdir", 0777) == OK &&
            std::filesystem::is_directory(create_unresolved_dir / "newdir") &&
            std::filesystem::is_regular_file(create_unresolved_backup) &&
            std::filesystem::exists(create_unresolved_meta),
        "mkdir still creates an unrelated directory beside unresolved recovery evidence");
  std::filesystem::remove_all(create_unresolved_dir);

  const auto truncate_unresolved_dir = mount_root / "utimes-truncate-unresolved";
  Check(create_interrupted_rename_fixture(truncate_unresolved_dir, "existing.dat",
                                          "installing"),
        "create unresolved truncate fixture");
  const auto truncate_unresolved_path = truncate_unresolved_dir / "existing.dat";
  {
    Common::File existing_file;
    Check(existing_file.Create(truncate_unresolved_path),
          "create mismatched destination for unresolved truncate fixture");
    uint32_t written = 0;
    existing_file.Write("keep", 4, &written);
    existing_file.Close();
  }
  const int truncate_readonly_fd = FileSystem::KernelOpen(
      "/savedata0/utimes-truncate-unresolved/existing.dat", 0, 0);
  Check(truncate_readonly_fd >= 3 &&
            FileSystem::KernelClose(truncate_readonly_fd) == OK &&
            FileSystem::KernelOpen(
                "/savedata0/utimes-truncate-unresolved/existing.dat", 0x402, 0666) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            FileSystem::KernelOpen(
                "/savedata0/utimes-truncate-unresolved/existing.dat", 0x602, 0666) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_regular_file(truncate_unresolved_path) &&
            std::filesystem::file_size(truncate_unresolved_path) == 4 &&
            std::filesystem::is_regular_file(truncate_unresolved_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::exists(truncate_unresolved_dir / ".kyty-rename-0.meta"),
        "read-only open of an unresolved destination works while truncating it is "
        "refused");
  std::filesystem::remove_all(truncate_unresolved_dir);

  const auto rolling_back_recovery_dir = mount_root / "utimes-rolling-back-recovery";
  Check(create_interrupted_rename_fixture(rolling_back_recovery_dir,
                                          "resumed-rolling-back.dat", "rolling_back"),
        "create rolling-back recovery fixture");
  std::error_code rolling_back_link_error;
  std::filesystem::create_hard_link(rolling_back_recovery_dir / "source",
                                    rolling_back_recovery_dir / "resumed-rolling-back.dat",
                                    rolling_back_link_error);
  std::filesystem::remove(rolling_back_recovery_dir / "source");
  Check(!rolling_back_link_error &&
            FileSystem::KernelStat(
                "/savedata0/utimes-rolling-back-recovery/resumed-rolling-back.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                rolling_back_recovery_dir / "resumed-rolling-back.dat") &&
            std::filesystem::file_size(
                rolling_back_recovery_dir / "resumed-rolling-back.dat") == 1 &&
            std::filesystem::is_regular_file(rolling_back_recovery_dir / "source") &&
            std::filesystem::file_size(rolling_back_recovery_dir / "source") == 0 &&
            !std::filesystem::exists(rolling_back_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(rolling_back_recovery_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery resumes rollback and restores the old destination");
  std::filesystem::remove_all(rolling_back_recovery_dir);

  const auto rolling_back_duplicate_source_dir =
      mount_root / "utimes-rolling-back-duplicate-source";
  Check(create_interrupted_rename_fixture(rolling_back_duplicate_source_dir,
                                          "destination.dat", "rolling_back"),
        "create rolling-back duplicate-source fixture");
  std::error_code rolling_back_duplicate_error;
  std::filesystem::create_hard_link(rolling_back_duplicate_source_dir / "source",
                                    rolling_back_duplicate_source_dir / "destination.dat",
                                    rolling_back_duplicate_error);
  sys_file_identity_t rolling_back_duplicate_source_identity {};
  sys_file_identity_t rolling_back_duplicate_backup_identity {};
  sys_file_identity_t rolling_back_duplicate_destination_before {};
  const bool          rolling_back_duplicate_ready =
      !rolling_back_duplicate_error &&
      SysFileGetEntryIdentity(rolling_back_duplicate_source_dir / "source",
                              rolling_back_duplicate_source_identity) &&
      SysFileGetEntryIdentity(rolling_back_duplicate_source_dir / ".kyty-rename-0",
                              rolling_back_duplicate_backup_identity) &&
      SysFileGetEntryIdentity(rolling_back_duplicate_source_dir / "destination.dat",
                              rolling_back_duplicate_destination_before) &&
      rolling_back_duplicate_source_identity.device ==
          rolling_back_duplicate_destination_before.device &&
      rolling_back_duplicate_source_identity.inode ==
          rolling_back_duplicate_destination_before.inode;
  {
    Common::File mutation_target;
    Check(rolling_back_duplicate_ready &&
              mutation_target.Create(rolling_back_duplicate_source_dir / "unrelated.dat"),
          "link destination to recorded source inode and create mutation target");
    mutation_target.Close();
  }
  sys_file_identity_t rolling_back_duplicate_source_after {};
  sys_file_identity_t rolling_back_duplicate_destination_after {};
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-rolling-back-duplicate-source/unrelated.dat",
            "/savedata0/utimes-rolling-back-duplicate-source/renamed.dat") == OK &&
            std::filesystem::is_regular_file(rolling_back_duplicate_source_dir /
                                             "destination.dat") &&
            std::filesystem::file_size(rolling_back_duplicate_source_dir /
                                       "destination.dat") == 1 &&
            SysFileGetEntryIdentity(rolling_back_duplicate_source_dir / "destination.dat",
                                    rolling_back_duplicate_destination_after) &&
            rolling_back_duplicate_destination_after.device ==
                rolling_back_duplicate_backup_identity.device &&
            rolling_back_duplicate_destination_after.inode ==
                rolling_back_duplicate_backup_identity.inode &&
            std::filesystem::is_regular_file(rolling_back_duplicate_source_dir / "source") &&
            std::filesystem::file_size(rolling_back_duplicate_source_dir / "source") == 0 &&
            SysFileGetEntryIdentity(rolling_back_duplicate_source_dir / "source",
                                    rolling_back_duplicate_source_after) &&
            rolling_back_duplicate_source_after.device ==
                rolling_back_duplicate_source_identity.device &&
            rolling_back_duplicate_source_after.inode ==
                rolling_back_duplicate_source_identity.inode &&
            std::filesystem::is_regular_file(rolling_back_duplicate_source_dir /
                                             "renamed.dat") &&
            !std::filesystem::exists(rolling_back_duplicate_source_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(
                rolling_back_duplicate_source_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(rolling_back_duplicate_source_dir) == false,
        "rolling-back recovery removes the duplicate source link at destination and restores "
        "the backup while preserving the source");
  std::filesystem::remove_all(rolling_back_duplicate_source_dir);

  const auto rolling_back_foreign_source_dir =
      mount_root / "utimes-rolling-back-foreign-source";
  Check(create_interrupted_rename_fixture(rolling_back_foreign_source_dir,
                                          "destination.dat", "rolling_back"),
        "create rolling-back foreign-source fixture");
  std::error_code rolling_back_foreign_error;
  std::filesystem::create_hard_link(rolling_back_foreign_source_dir / "source",
                                    rolling_back_foreign_source_dir / "destination.dat",
                                    rolling_back_foreign_error);
  std::filesystem::remove(rolling_back_foreign_source_dir / "source");
  {
    Common::File foreign_source;
    Check(!rolling_back_foreign_error &&
              foreign_source.Create(rolling_back_foreign_source_dir / "source"),
          "replace source with a foreign entry for rolling-back fixture");
    uint32_t written = 0;
    foreign_source.Write("foreign", 7, &written);
    foreign_source.Close();
  }
  sys_file_identity_t rolling_back_foreign_destination_identity {};
  sys_file_identity_t rolling_back_foreign_source_identity {};
  const bool          rolling_back_foreign_ready =
      SysFileGetEntryIdentity(rolling_back_foreign_source_dir / "destination.dat",
                              rolling_back_foreign_destination_identity) &&
      SysFileGetEntryIdentity(rolling_back_foreign_source_dir / "source",
                              rolling_back_foreign_source_identity);
  Check(rolling_back_foreign_ready &&
            FileSystem::KernelStat(
                "/savedata0/utimes-rolling-back-foreign-source/destination.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                rolling_back_foreign_source_dir / "destination.dat") &&
            std::filesystem::file_size(
                rolling_back_foreign_source_dir / "destination.dat") == 0 &&
            std::filesystem::is_regular_file(rolling_back_foreign_source_dir / "source") &&
            std::filesystem::file_size(rolling_back_foreign_source_dir / "source") == 7 &&
            std::filesystem::is_regular_file(rolling_back_foreign_source_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::file_size(
                rolling_back_foreign_source_dir / ".kyty-rename-0") == 1 &&
            std::filesystem::exists(
                rolling_back_foreign_source_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(rolling_back_foreign_source_dir) == true,
        "rolling-back recovery leaves a duplicate source destination unresolved when the "
        "source name holds a foreign entry");
  sys_file_identity_t rolling_back_foreign_destination_after {};
  sys_file_identity_t rolling_back_foreign_source_after {};
  Check(FileSystem::KernelUnlink(
            "/savedata0/utimes-rolling-back-foreign-source/destination.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_regular_file(
                rolling_back_foreign_source_dir / "destination.dat") &&
            std::filesystem::file_size(
                rolling_back_foreign_source_dir / "destination.dat") == 0 &&
            SysFileGetEntryIdentity(rolling_back_foreign_source_dir / "destination.dat",
                                    rolling_back_foreign_destination_after) &&
            rolling_back_foreign_destination_after.device ==
                rolling_back_foreign_destination_identity.device &&
            rolling_back_foreign_destination_after.inode ==
                rolling_back_foreign_destination_identity.inode &&
            std::filesystem::is_regular_file(rolling_back_foreign_source_dir / "source") &&
            std::filesystem::file_size(rolling_back_foreign_source_dir / "source") == 7 &&
            SysFileGetEntryIdentity(rolling_back_foreign_source_dir / "source",
                                    rolling_back_foreign_source_after) &&
            rolling_back_foreign_source_after.device ==
                rolling_back_foreign_source_identity.device &&
            rolling_back_foreign_source_after.inode ==
                rolling_back_foreign_source_identity.inode &&
            std::filesystem::is_regular_file(rolling_back_foreign_source_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::exists(
                rolling_back_foreign_source_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(rolling_back_foreign_source_dir) == true,
        "mutation returns EIO while the duplicate source destination with a foreign source "
        "stays unresolved");
  std::filesystem::remove_all(rolling_back_foreign_source_dir);

  // An unresolved RollingBack record whose source is vacant also blocks creating entries
  // beneath the source path, so a directory cannot be created there before the rollback.
  const auto rolling_back_vacant_source_dir =
      mount_root / "utimes-rolling-back-vacant-source";
  Check(create_interrupted_rename_fixture(rolling_back_vacant_source_dir,
                                          "destination.dat", "rolling_back"),
        "create rolling-back vacant-source fixture");
  // Allocate the foreign entry before freeing the recorded source so the host filesystem
  // cannot recycle the source inode for the destination.
  sys_file_identity_t rolling_back_vacant_foreign_staging {};
  {
    Common::File foreign_staging;
    uint32_t     foreign_written = 0;
    const bool foreign_created =
        foreign_staging.Create(rolling_back_vacant_source_dir / "foreign.staging");
    if (foreign_created) {
      foreign_staging.Write("xy", 2, &foreign_written);
    }
    Check(foreign_created && foreign_written == 2,
          "create foreign destination entry for rolling-back vacant-source fixture");
    foreign_staging.Close();
  }
  Check(SysFileGetEntryIdentity(rolling_back_vacant_source_dir / "foreign.staging",
                                rolling_back_vacant_foreign_staging),
        "read foreign destination identity for rolling-back vacant-source fixture");
  std::filesystem::remove(rolling_back_vacant_source_dir / "source");
  std::error_code rolling_back_vacant_rename_error;
  std::filesystem::rename(rolling_back_vacant_source_dir / "foreign.staging",
                          rolling_back_vacant_source_dir / "destination.dat",
                          rolling_back_vacant_rename_error);
  Check(!rolling_back_vacant_rename_error,
        "move foreign destination entry into place for rolling-back vacant-source fixture");
  sys_file_identity_t rolling_back_vacant_destination_after {};
  Check(FileSystem::KernelOpen(
            "/savedata0/utimes-rolling-back-vacant-source/source/child", 0x202, 0666) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            !std::filesystem::exists(rolling_back_vacant_source_dir / "source") &&
            std::filesystem::is_regular_file(rolling_back_vacant_source_dir /
                                             "destination.dat") &&
            std::filesystem::file_size(rolling_back_vacant_source_dir /
                                       "destination.dat") == 2 &&
            SysFileGetEntryIdentity(rolling_back_vacant_source_dir / "destination.dat",
                                    rolling_back_vacant_destination_after) &&
            rolling_back_vacant_destination_after.device ==
                rolling_back_vacant_foreign_staging.device &&
            rolling_back_vacant_destination_after.inode ==
                rolling_back_vacant_foreign_staging.inode &&
            std::filesystem::is_regular_file(rolling_back_vacant_source_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::exists(
                rolling_back_vacant_source_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(rolling_back_vacant_source_dir) == true,
        "an unresolved rolling-back source blocks creating a descendant beneath the vacant "
        "source path");
  // The sibling path must not traverse the vacant source component: ".." after a missing
  // component is ENOENT by POSIX resolution rules, independent of the recovery record.
  const int rolling_back_vacant_sibling_fd = FileSystem::KernelOpen(
      "/savedata0/utimes-rolling-back-vacant-source/unrelated.dat", 0x202, 0666);
  Check(rolling_back_vacant_sibling_fd >= 3 &&
            FileSystem::KernelClose(rolling_back_vacant_sibling_fd) == OK &&
            std::filesystem::is_regular_file(
                rolling_back_vacant_source_dir / "unrelated.dat"),
        "entries beside the unresolved source path stay mutable");
  std::filesystem::remove_all(rolling_back_vacant_source_dir);

  const auto hard_link_rolling_back_dir =
      mount_root / "utimes-rolling-back-hard-link-fallback";
  Check(create_interrupted_rename_fixture(hard_link_rolling_back_dir, "destination.dat",
                                          "rolling_back"),
        "create interrupted hard-link rolling-back fixture");
  std::error_code hard_link_rolling_back_error;
  std::filesystem::create_hard_link(hard_link_rolling_back_dir / ".kyty-rename-0",
                                    hard_link_rolling_back_dir / "destination.dat",
                                    hard_link_rolling_back_error);
  sys_file_identity_t hard_link_rolling_back_identity {};
  const bool hard_link_rolling_back_identity_known =
      !hard_link_rolling_back_error &&
      SysFileGetEntryIdentity(hard_link_rolling_back_dir / "destination.dat",
                              hard_link_rolling_back_identity);
  {
    Common::File mutation_target;
    Check(!hard_link_rolling_back_error &&
              mutation_target.Create(hard_link_rolling_back_dir / "unrelated.dat"),
          "link destination to the recorded backup inode and create mutation target");
    mutation_target.Close();
  }
  sys_file_identity_t hard_link_rolling_back_after {};
  Check(FileSystem::KernelRename(
            "/savedata0/utimes-rolling-back-hard-link-fallback/unrelated.dat",
            "/savedata0/utimes-rolling-back-hard-link-fallback/renamed.dat") == OK &&
            std::filesystem::is_regular_file(
                hard_link_rolling_back_dir / "destination.dat") &&
            std::filesystem::file_size(
                hard_link_rolling_back_dir / "destination.dat") == 1 &&
            SysFileGetEntryIdentity(hard_link_rolling_back_dir / "destination.dat",
                                    hard_link_rolling_back_after) &&
            hard_link_rolling_back_identity_known &&
            hard_link_rolling_back_after.device ==
                hard_link_rolling_back_identity.device &&
            hard_link_rolling_back_after.inode == hard_link_rolling_back_identity.inode &&
            std::filesystem::is_regular_file(hard_link_rolling_back_dir / "source") &&
            std::filesystem::file_size(hard_link_rolling_back_dir / "source") == 0 &&
            std::filesystem::is_regular_file(hard_link_rolling_back_dir / "renamed.dat") &&
            !std::filesystem::exists(hard_link_rolling_back_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(hard_link_rolling_back_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(hard_link_rolling_back_dir) == false,
        "rolling-back recovery cancels an interrupted hard-link restore and preserves "
        "destination and source");
  std::filesystem::remove_all(hard_link_rolling_back_dir);

  const auto foreign_rolling_back_dir =
      mount_root / "utimes-rolling-back-foreign-destination";
  Check(create_interrupted_rename_fixture(foreign_rolling_back_dir, "destination.dat",
                                          "rolling_back"),
        "create rolling-back foreign-destination fixture");
  {
    Common::File foreign_destination;
    Check(foreign_destination.Create(foreign_rolling_back_dir / "destination.dat"),
          "create rolling-back foreign destination entry");
    uint32_t written = 0;
    foreign_destination.Write("foreign", 7, &written);
    foreign_destination.Close();
  }
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-rolling-back-foreign-destination/destination.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                foreign_rolling_back_dir / "destination.dat") &&
            std::filesystem::file_size(foreign_rolling_back_dir / "destination.dat") == 7 &&
            std::filesystem::is_regular_file(foreign_rolling_back_dir / ".kyty-rename-0") &&
            std::filesystem::is_regular_file(foreign_rolling_back_dir / "source") &&
            std::filesystem::exists(foreign_rolling_back_dir / ".kyty-rename-0.meta") &&
            has_rename_recovery_artifact(foreign_rolling_back_dir) == true,
        "rolling-back recovery leaves a foreign destination unresolved and preserves backup "
        "and metadata");
  Check(FileSystem::KernelUnlink(
            "/savedata0/utimes-rolling-back-foreign-destination/destination.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
            std::filesystem::is_regular_file(
                foreign_rolling_back_dir / "destination.dat") &&
            std::filesystem::file_size(foreign_rolling_back_dir / "destination.dat") == 7 &&
            std::filesystem::is_regular_file(foreign_rolling_back_dir / ".kyty-rename-0") &&
            std::filesystem::is_regular_file(foreign_rolling_back_dir / "source") &&
            std::filesystem::exists(foreign_rolling_back_dir / ".kyty-rename-0.meta"),
        "mutation returns EIO while a rolling-back record with a foreign destination stays "
        "unresolved");
  std::filesystem::remove_all(foreign_rolling_back_dir);

  const auto rolling_back_missing_backup_dir =
      mount_root / "utimes-rolling-back-missing-backup";
  Check(create_interrupted_rename_fixture(rolling_back_missing_backup_dir,
                                          "retained-rolling-back.dat", "rolling_back"),
        "create rolling-back missing-backup recovery fixture");
  Check(std::filesystem::remove(rolling_back_missing_backup_dir / ".kyty-rename-0"),
        "remove rolling-back backup before replay");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-rolling-back-missing-backup/retained-rolling-back.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(rolling_back_missing_backup_dir /
                                     "retained-rolling-back.dat") &&
            !std::filesystem::exists(rolling_back_missing_backup_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(
                rolling_back_missing_backup_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery retires metadata when the backup is already absent");
  std::filesystem::remove_all(rolling_back_missing_backup_dir);

  const auto rolling_back_substituted_dir =
      mount_root / "utimes-rolling-back-substituted";
  Check(create_interrupted_rename_fixture(rolling_back_substituted_dir,
                                          "resumed-substituted.dat", "rolling_back"),
        "create rolling-back substituted-backup fixture");
  std::error_code rolling_back_substituted_link_error;
  std::filesystem::create_hard_link(rolling_back_substituted_dir / "source",
                                    rolling_back_substituted_dir / "resumed-substituted.dat",
                                    rolling_back_substituted_link_error);
  std::filesystem::remove(rolling_back_substituted_dir / "source");
  const auto rolling_back_substituted_backup = rolling_back_substituted_dir / ".kyty-rename-0";
  const auto rolling_back_substituted_original =
      rolling_back_substituted_dir / "original-substituted-backup";
  std::filesystem::rename(rolling_back_substituted_backup,
                          rolling_back_substituted_original);
  Common::File rolling_back_substitute;
  Check(!rolling_back_substituted_link_error &&
            rolling_back_substitute.Create(rolling_back_substituted_backup),
        "create rolling-back substitute backup fixture");
  uint32_t rolling_back_substitute_written = 0;
  rolling_back_substitute.Write("substitute", 10, &rolling_back_substitute_written);
  rolling_back_substitute.Close();
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-rolling-back-substituted/resumed-substituted.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                rolling_back_substituted_dir / "resumed-substituted.dat") &&
            std::filesystem::file_size(
                rolling_back_substituted_dir / "resumed-substituted.dat") == 0 &&
            !std::filesystem::exists(rolling_back_substituted_dir / "source") &&
            std::filesystem::is_regular_file(rolling_back_substituted_backup) &&
            std::filesystem::file_size(rolling_back_substituted_backup) == 10 &&
            std::filesystem::exists(rolling_back_substituted_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery refuses a substituted backup and retains destination, backup "
        "and metadata");
  std::filesystem::remove_all(rolling_back_substituted_dir);

  const auto rolling_back_missing_dest_substituted_dir =
      mount_root / "utimes-rolling-back-missing-dest-substituted";
  Check(create_interrupted_rename_fixture(rolling_back_missing_dest_substituted_dir,
                                          "vacant-substituted.dat", "rolling_back"),
        "create vacant rolling-back substituted-backup fixture");
  {
    const auto backup = rolling_back_missing_dest_substituted_dir / ".kyty-rename-0";
    const auto original = rolling_back_missing_dest_substituted_dir / "original-vacant-backup";
    std::filesystem::rename(backup, original);
    Common::File substitute;
    Check(substitute.Create(backup), "create vacant rolling-back substitute fixture");
    uint32_t written = 0;
    substitute.Write("substitute", 10, &written);
    substitute.Close();
  }
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-rolling-back-missing-dest-substituted/"
            "vacant-substituted.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(
                rolling_back_missing_dest_substituted_dir / "vacant-substituted.dat") &&
            std::filesystem::is_regular_file(
                rolling_back_missing_dest_substituted_dir / ".kyty-rename-0") &&
            std::filesystem::file_size(
                rolling_back_missing_dest_substituted_dir / ".kyty-rename-0") == 10 &&
            std::filesystem::exists(
                rolling_back_missing_dest_substituted_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery with a vacant destination does not restore a substituted "
        "backup and retains metadata");
  std::filesystem::remove_all(rolling_back_missing_dest_substituted_dir);

  const auto rolling_back_claimed_dir = mount_root / "utimes-rolling-back-claimed";
  const std::string rolling_back_claimed_name = ".kyty-rename-0.meta.tmp-retire-2";
  Check(create_interrupted_rename_fixture(rolling_back_claimed_dir,
                                          "restored-rolling-back-claim.dat", "rolling_back",
                                          {}, {}, true, rolling_back_claimed_name),
        "create rolling-back claimed-backup fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-rolling-back-claimed/restored-rolling-back-claim.dat",
            &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                rolling_back_claimed_dir / "restored-rolling-back-claim.dat") &&
            std::filesystem::file_size(
                rolling_back_claimed_dir / "restored-rolling-back-claim.dat") == 1 &&
            !std::filesystem::exists(rolling_back_claimed_dir / rolling_back_claimed_name) &&
            !std::filesystem::exists(rolling_back_claimed_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery restores a recorded claimed backup when the destination is "
        "vacant");
  std::filesystem::remove_all(rolling_back_claimed_dir);

  const auto rolling_back_missing_backup_unsynced_dir =
      mount_root / "utimes-rolling-back-missing-backup-unsynced";
  const auto rolling_back_missing_backup_unsynced_source =
      mount_root / "utimes-rolling-back-missing-backup-source-missing" / "source";
  Check(create_interrupted_rename_fixture(rolling_back_missing_backup_unsynced_dir,
                                          "retained-unsynced-rolling-back.dat",
                                          "rolling_back", {},
                                          rolling_back_missing_backup_unsynced_source),
        "create unsynced rolling-back missing-backup recovery fixture");
  Check(std::filesystem::remove(rolling_back_missing_backup_unsynced_dir /
                                ".kyty-rename-0"),
        "remove unsynced rolling-back backup before replay");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-rolling-back-missing-backup-unsynced/"
            "retained-unsynced-rolling-back.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(rolling_back_missing_backup_unsynced_dir /
                                     "retained-unsynced-rolling-back.dat") &&
            std::filesystem::exists(
                rolling_back_missing_backup_unsynced_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery retains metadata when recovery directories cannot be "
        "synchronized");
  std::filesystem::remove_all(rolling_back_missing_backup_unsynced_dir);

  // A restored backup whose directory sync failed keeps its metadata on later passes and blocks
  // destination mutations until the retried sync succeeds.
  for (const auto* restored_state: {"staged", "installing"}) {
    const std::string restored_state_name(restored_state);
    const auto restored_sync_dir =
        mount_root / ("utimes-restored-sync-" + restored_state_name);
    const auto restored_sync_source_dir =
        mount_root / ("utimes-restored-sync-missing-" + restored_state_name);
    const auto restored_sync_source = restored_sync_source_dir / "source";
    const auto restored_sync_name =
        "restored-unsynced-" + restored_state_name + ".dat";
    Check(create_interrupted_rename_fixture(restored_sync_dir, restored_sync_name,
                                            restored_state_name, {}, restored_sync_source),
          "create restored backup-absent recovery fixture");
    std::error_code restored_sync_error;
    std::filesystem::rename(restored_sync_dir / ".kyty-rename-0",
                            restored_sync_dir / restored_sync_name, restored_sync_error);
    const bool restored_backup_moved = !restored_sync_error;
    Check(restored_backup_moved && !restored_sync_error,
          "move restored backup to destination before reconciliation");
    const auto restored_guest = "/savedata0/" + restored_sync_dir.filename().string() +
                                "/" + restored_sync_name;
    Check(FileSystem::KernelStat(restored_guest.c_str(), &recovered_stat) == OK &&
              std::filesystem::is_regular_file(restored_sync_dir / restored_sync_name) &&
              std::filesystem::exists(restored_sync_dir / ".kyty-rename-0.meta") &&
              !std::filesystem::exists(restored_sync_dir / ".kyty-rename-0"),
          "restored recovery retains metadata when the retried directory sync fails");
    Check(FileSystem::KernelUnlink(restored_guest.c_str()) ==
              Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(restored_sync_dir / restored_sync_name) &&
              std::filesystem::exists(restored_sync_dir / ".kyty-rename-0.meta"),
          "restored recovery with a pending sync blocks destination mutation");
    Check(std::filesystem::create_directories(restored_sync_source_dir),
          "create missing cross-directory source parent for sync retry");
    Check(FileSystem::KernelUnlink(restored_guest.c_str()) == OK &&
              !std::filesystem::exists(restored_sync_dir / restored_sync_name) &&
              !std::filesystem::exists(restored_sync_dir / ".kyty-rename-0.meta"),
          "restored recovery retires metadata after the directory sync succeeds");
    std::filesystem::remove_all(restored_sync_dir);
    std::filesystem::remove_all(restored_sync_source_dir);
  }

  const auto unauthorized_rolling_back_dir =
      mount_root / "utimes-unauthorized-rolling-back";
  const auto unauthorized_rolling_back_source_dir =
      mount_root.parent_path() /
      (mount_root.filename().string() + "-utimes-rolling-back-outside");
  const auto unauthorized_rolling_back_source =
      unauthorized_rolling_back_source_dir / "source";
  Check(std::filesystem::create_directories(unauthorized_rolling_back_source_dir),
        "create unauthorized rolling-back source directory outside the mount");
  Check(create_interrupted_rename_fixture(
            unauthorized_rolling_back_dir, "refused-rolling-back.dat", "rolling_back", {},
            unauthorized_rolling_back_source),
        "create unauthorized rolling-back recovery fixture");
  std::error_code unauthorized_rolling_back_link_error;
  std::filesystem::create_hard_link(
      unauthorized_rolling_back_dir / "source",
      unauthorized_rolling_back_dir / "refused-rolling-back.dat",
      unauthorized_rolling_back_link_error);
  std::filesystem::remove(unauthorized_rolling_back_dir / "source");
  Check(!unauthorized_rolling_back_link_error &&
            FileSystem::KernelStat(
                "/savedata0/utimes-unauthorized-rolling-back/refused-rolling-back.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                unauthorized_rolling_back_dir / "refused-rolling-back.dat") &&
            std::filesystem::file_size(
                unauthorized_rolling_back_dir / "refused-rolling-back.dat") == 0 &&
            !std::filesystem::exists(unauthorized_rolling_back_source) &&
            std::filesystem::is_regular_file(
                unauthorized_rolling_back_dir / ".kyty-rename-0") &&
            std::filesystem::exists(
                unauthorized_rolling_back_dir / ".kyty-rename-0.meta"),
        "rolling-back recovery refuses an unauthorized source directory and retains backups");
  std::filesystem::remove_all(unauthorized_rolling_back_dir);
  std::filesystem::remove_all(unauthorized_rolling_back_source_dir);

  const auto cross_dir_recovery_dir = mount_root / "utimes-cross-dir-recovery";
  const auto cross_dir_source_dir = mount_root / "utimes-cross-dir-recovery-source";
  Check(std::filesystem::create_directories(cross_dir_recovery_dir) &&
            std::filesystem::create_directories(cross_dir_source_dir),
        "create cross-directory rolling-back recovery directories");
  const auto cross_dir_backup = cross_dir_recovery_dir / ".kyty-rename-0";
  const auto cross_dir_meta = cross_dir_recovery_dir / ".kyty-rename-0.meta";
  const auto cross_dir_destination = cross_dir_recovery_dir / "restored-cross-dir.dat";
  const auto cross_dir_source = cross_dir_source_dir / "source";
  Common::File cross_dir_backup_file;
  Common::File cross_dir_source_file;
  Common::File cross_dir_meta_file;
  Check(cross_dir_backup_file.Create(cross_dir_backup) &&
            cross_dir_source_file.Create(cross_dir_source) &&
            cross_dir_meta_file.Create(cross_dir_meta),
        "create cross-directory rolling-back recovery fixtures");
  uint32_t cross_dir_written = 0;
  cross_dir_backup_file.Write("o", 1, &cross_dir_written);
  cross_dir_backup_file.Close();
  cross_dir_source_file.Close();
  sys_file_identity_t cross_dir_identity {};
  const bool cross_dir_identity_known =
      SysFileGetEntryIdentity(cross_dir_source, cross_dir_identity);
  sys_file_identity_t cross_dir_backup_identity {};
  const bool cross_dir_backup_identity_known =
      SysFileGetEntryIdentity(cross_dir_backup, cross_dir_backup_identity);
  const std::string cross_dir_destination_name = "restored-cross-dir.dat";
  const std::string cross_dir_source_string = Common::PathToString(cross_dir_source);
  const std::string cross_dir_meta_contents =
      "kyty-rename-v2\nstate=rolling_back\nsource_identity=" +
      std::string(cross_dir_identity_known ? "1" : "0") + "\nsource_device=" +
      std::to_string(cross_dir_identity.device) + "\nsource_inode=" +
      std::to_string(cross_dir_identity.inode) + "\nbackup_identity=" +
      std::string(cross_dir_backup_identity_known ? "1" : "0") + "\nbackup_device=" +
      std::to_string(cross_dir_backup_identity.device) + "\nbackup_inode=" +
      std::to_string(cross_dir_backup_identity.inode) + "\ndestination_length=" +
      std::to_string(cross_dir_destination_name.size()) + "\nsource_length=" +
      std::to_string(cross_dir_source_string.size()) + "\n" +
      cross_dir_destination_name + cross_dir_source_string;
  cross_dir_meta_file.Write(cross_dir_meta_contents.data(),
                            static_cast<uint32_t>(cross_dir_meta_contents.size()),
                            &cross_dir_written);
  cross_dir_meta_file.Close();
  std::error_code cross_dir_link_error;
  std::filesystem::create_hard_link(cross_dir_source, cross_dir_destination,
                                    cross_dir_link_error);
  if (!cross_dir_link_error) {
    std::filesystem::remove(cross_dir_source, cross_dir_link_error);
  }
  Check(!cross_dir_link_error &&
            FileSystem::KernelStat(
                "/savedata0/utimes-cross-dir-recovery/restored-cross-dir.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(cross_dir_destination) &&
            std::filesystem::file_size(cross_dir_destination) == 1 &&
            std::filesystem::is_regular_file(cross_dir_source) &&
            std::filesystem::file_size(cross_dir_source) == 0 &&
            !std::filesystem::exists(cross_dir_backup) &&
            !std::filesystem::exists(cross_dir_meta),
        "cross-directory rolling-back recovery restores both parents and cleans metadata");
  std::filesystem::remove_all(cross_dir_recovery_dir);
  std::filesystem::remove_all(cross_dir_source_dir);

  const auto cross_dir_installed_dir =
      mount_root / "utimes-cross-dir-installed-recovery";
  const auto cross_dir_installed_source_dir =
      mount_root / "utimes-cross-dir-installed-source";
  Check(std::filesystem::create_directories(cross_dir_installed_source_dir),
        "create cross-directory installed source directory");
  const auto cross_dir_installed_source = cross_dir_installed_source_dir / "source";
  Common::File cross_dir_installed_source_file;
  Check(cross_dir_installed_source_file.Create(cross_dir_installed_source),
        "create cross-directory installed source fixture");
  cross_dir_installed_source_file.Close();
  Check(create_interrupted_rename_fixture(
            cross_dir_installed_dir, "retired-cross-dir-installed.dat", "installed", {},
            cross_dir_installed_source),
        "create cross-directory installed recovery fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-cross-dir-installed-recovery/"
            "retired-cross-dir-installed.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(
                cross_dir_installed_dir / "retired-cross-dir-installed.dat") &&
            !std::filesystem::exists(cross_dir_installed_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(cross_dir_installed_dir / ".kyty-rename-0.meta"),
        "cross-directory installed recovery cleans up both parent directories");
  std::filesystem::remove_all(cross_dir_installed_dir);
  std::filesystem::remove_all(cross_dir_installed_source_dir);

  const auto cross_dir_committed_dir =
      mount_root / "utimes-cross-dir-committed-recovery";
  const auto cross_dir_committed_source_dir =
      mount_root.parent_path() /
      (mount_root.filename().string() + "-utimes-cross-dir-committed-outside");
  Check(std::filesystem::create_directories(cross_dir_committed_source_dir),
        "create unauthorized cross-directory committed source directory");
  const auto cross_dir_committed_source = cross_dir_committed_source_dir / "source";
  Common::File cross_dir_committed_source_file;
  Check(cross_dir_committed_source_file.Create(cross_dir_committed_source),
        "create unauthorized cross-directory committed source fixture");
  cross_dir_committed_source_file.Close();
  Check(create_interrupted_rename_fixture(
            cross_dir_committed_dir, "retired-cross-dir-committed.dat", "committed", {},
            cross_dir_committed_source),
        "create unauthorized cross-directory committed recovery fixture");
  Check(FileSystem::KernelStat(
            "/savedata0/utimes-cross-dir-committed-recovery/"
            "retired-cross-dir-committed.dat",
            &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_regular_file(cross_dir_committed_dir /
                                             ".kyty-rename-0") &&
            std::filesystem::exists(cross_dir_committed_dir /
                                    ".kyty-rename-0.meta") &&
            !std::filesystem::exists(
                cross_dir_committed_dir / "retired-cross-dir-committed.dat"),
        "cross-directory committed recovery retains backups when source parent is "
        "unauthorized");
  std::filesystem::remove_all(cross_dir_committed_dir);
  std::filesystem::remove_all(cross_dir_committed_source_dir);

  const auto cross_dir_installing_dir =
      mount_root / "utimes-cross-dir-installing-recovery";
  const auto cross_dir_installing_source_dir =
      mount_root.parent_path() /
      (mount_root.filename().string() + "-utimes-cross-dir-installing-outside");
  Check(std::filesystem::create_directories(cross_dir_installing_source_dir),
        "create unauthorized cross-directory installing source directory");
  const auto cross_dir_installing_source = cross_dir_installing_source_dir / "source";
  Common::File cross_dir_installing_source_file;
  Check(cross_dir_installing_source_file.Create(cross_dir_installing_source),
        "create unauthorized cross-directory installing source fixture");
  cross_dir_installing_source_file.Close();
  Check(create_interrupted_rename_fixture(
            cross_dir_installing_dir, "matched-cross-dir-installing.dat", "installing", {},
            cross_dir_installing_source),
        "create unauthorized cross-directory installing recovery fixture");
  std::error_code cross_dir_installing_link_error;
  std::filesystem::create_hard_link(
      cross_dir_installing_dir / "source",
      cross_dir_installing_dir / "matched-cross-dir-installing.dat",
      cross_dir_installing_link_error);
  Check(!cross_dir_installing_link_error &&
            FileSystem::KernelStat(
                "/savedata0/utimes-cross-dir-installing-recovery/"
                "matched-cross-dir-installing.dat",
                &recovered_stat) == OK &&
            std::filesystem::is_regular_file(
                cross_dir_installing_dir / "matched-cross-dir-installing.dat") &&
            std::filesystem::is_regular_file(
                cross_dir_installing_dir / ".kyty-rename-0") &&
            std::filesystem::exists(
                cross_dir_installing_dir / ".kyty-rename-0.meta"),
        "cross-directory installing matched-destination recovery retains backups when "
        "source parent is unauthorized");
  std::filesystem::remove_all(cross_dir_installing_dir);
  std::filesystem::remove_all(cross_dir_installing_source_dir);

  const auto alias_open_recovery_dir = mount_root / "utimes-alias-open-recovery";
  const auto alias_open_target = alias_open_recovery_dir / "target-dir";
  std::filesystem::create_directories(alias_open_target);
  Check(create_interrupted_rename_fixture(alias_open_recovery_dir, "alias", "staged",
                                          alias_open_target),
        "create directory symlink open recovery fixture");
  const int alias_open_fd = FileSystem::KernelOpen(
      "/savedata0/utimes-alias-open-recovery/alias/", 0x00020000, 0);
  Check(alias_open_fd >= 3 &&
            std::filesystem::is_symlink(alias_open_recovery_dir / "alias") &&
            std::filesystem::is_directory(alias_open_target) &&
            !std::filesystem::exists(alias_open_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(alias_open_recovery_dir / ".kyty-rename-0.meta"),
        "directory-qualified open recovers a staged directory symlink");
  if (alias_open_fd >= 3) {
    FileSystem::KernelClose(alias_open_fd);
  }
  Check(FileSystem::KernelOpen("/savedata0/utimes-alias-open-recovery/source/", 0, 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelOpen("/savedata0/utimes-alias-open-recovery/missing-dir/",
                                   0x00020000, 0) == Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "trailing separator still rejects regular files and missing directories");
  std::filesystem::remove_all(alias_open_recovery_dir);

  const auto alias_stat_recovery_dir = mount_root / "utimes-alias-stat-recovery";
  const auto alias_stat_target = alias_stat_recovery_dir / "target-dir";
  std::filesystem::create_directories(alias_stat_target);
  Check(create_interrupted_rename_fixture(alias_stat_recovery_dir, "alias", "staged",
                                          alias_stat_target),
        "create directory symlink stat recovery fixture");
  Check(FileSystem::KernelStat("/savedata0/utimes-alias-stat-recovery/alias/",
                               &recovered_stat) == OK &&
            std::filesystem::is_symlink(alias_stat_recovery_dir / "alias") &&
            std::filesystem::is_directory(alias_stat_target) &&
            !std::filesystem::exists(alias_stat_recovery_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(alias_stat_recovery_dir / ".kyty-rename-0.meta"),
        "directory-qualified stat recovers a staged directory symlink");
  Check(FileSystem::KernelStat("/savedata0/utimes-alias-stat-recovery/source/",
                               &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat("/savedata0/utimes-alias-stat-recovery/missing-dir/",
                                   &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "trailing separator stat still rejects regular files and missing directories");
  std::filesystem::remove_all(alias_stat_recovery_dir);

  const auto alias_pending_dir = mount_root / "utimes-alias-pending-recovery";
  const auto alias_pending_target = alias_pending_dir / "target-dir";
  const auto alias_pending_child = alias_pending_target / "child";
  const auto reset_alias_pending_fixture = [&]() {
    std::error_code reset_error;
    std::filesystem::remove_all(alias_pending_dir, reset_error);
    std::filesystem::create_directories(alias_pending_target);
    Common::File child_file;
    if (!child_file.Create(alias_pending_child)) {
      return false;
    }
    uint32_t child_written = 0;
    child_file.Write("abc", 3, &child_written);
    child_file.Close();
    return create_interrupted_rename_fixture(alias_pending_dir, "alias", "staged",
                                             alias_pending_target);
  };
  Check(reset_alias_pending_fixture(),
        "create pending-ancestor directory symlink recovery fixture");
  const int alias_pending_fd = FileSystem::KernelOpen(
      "/savedata0/utimes-alias-pending-recovery/alias/child", 0, 0);
  Check(alias_pending_fd >= 3 &&
            std::filesystem::is_symlink(alias_pending_dir / "alias") &&
            std::filesystem::is_directory(alias_pending_target) &&
            std::filesystem::is_regular_file(alias_pending_child) &&
            !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0.meta"),
        "open reconciles a staged directory symlink recorded in a pending ancestor");
  if (alias_pending_fd >= 3) {
    FileSystem::KernelClose(alias_pending_fd);
  }
  const auto alias_pending_reconciled = [&]() {
    return std::filesystem::is_symlink(alias_pending_dir / "alias") &&
           std::filesystem::is_directory(alias_pending_target) &&
           std::filesystem::is_regular_file(alias_pending_child) &&
           std::filesystem::is_regular_file(alias_pending_dir / "source") &&
           !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0") &&
           !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0.meta");
  };
  Check(reset_alias_pending_fixture(),
        "reset pending-ancestor fixture for reachability of alias path");
  Check(FileSystem::KernelCheckReachability(
            "/savedata0/utimes-alias-pending-recovery/alias") == OK &&
            alias_pending_reconciled(),
        "check reachability reconciles a pending-ancestor staged directory symlink for the "
        "alias path");
  Check(reset_alias_pending_fixture(),
        "reset pending-ancestor fixture for reachability of alias slash path");
  Check(FileSystem::KernelCheckReachability(
            "/savedata0/utimes-alias-pending-recovery/alias/") == OK &&
            alias_pending_reconciled(),
        "check reachability reconciles a pending-ancestor staged directory symlink for the "
        "alias slash path");
  Check(reset_alias_pending_fixture(),
        "reset pending-ancestor fixture for reachability of alias child path");
  Check(FileSystem::KernelCheckReachability(
            "/savedata0/utimes-alias-pending-recovery/alias/child") == OK &&
            alias_pending_reconciled(),
        "check reachability reconciles a pending-ancestor staged directory symlink for the "
        "alias child path");
  Check(reset_alias_pending_fixture(),
        "reset pending-ancestor fixture for stat of alias path");
  Check(FileSystem::KernelStat("/savedata0/utimes-alias-pending-recovery/alias",
                               &recovered_stat) == OK &&
            alias_pending_reconciled(),
        "stat reconciles a pending-ancestor staged directory symlink for the alias path");
  Check(reset_alias_pending_fixture(),
        "reset pending-ancestor fixture for stat of alias slash path");
  Check(FileSystem::KernelStat("/savedata0/utimes-alias-pending-recovery/alias/",
                               &recovered_stat) == OK &&
            alias_pending_reconciled(),
        "stat reconciles a pending-ancestor staged directory symlink for the alias slash "
        "path");
  Check(reset_alias_pending_fixture(),
        "reset pending-ancestor fixture for stat of alias child path");
  Check(FileSystem::KernelStat("/savedata0/utimes-alias-pending-recovery/alias/child",
                               &recovered_stat) == OK &&
            alias_pending_reconciled(),
        "stat reconciles a pending-ancestor staged directory symlink for the alias child "
        "path");
  Check(reset_alias_pending_fixture() &&
            FileSystem::KernelUtimes(
                "/savedata0/utimes-alias-pending-recovery/alias/", nullptr) == OK &&
            std::filesystem::is_symlink(alias_pending_dir / "alias") &&
            !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0.meta"),
        "utimes reconciles a pending-ancestor staged directory symlink");
  Check(reset_alias_pending_fixture() &&
            FileSystem::KernelTruncate(
                "/savedata0/utimes-alias-pending-recovery/alias/", 0) ==
                Libs::LibKernel::KERNEL_ERROR_EISDIR &&
            std::filesystem::is_symlink(alias_pending_dir / "alias") &&
            std::filesystem::is_directory(alias_pending_target) &&
            !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0") &&
            !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0.meta"),
        "truncate reconciles a pending-ancestor directory symlink and reports EISDIR");
  Check(reset_alias_pending_fixture() &&
            [&]() {
              const int dot_fd = FileSystem::KernelOpen(
                  "/savedata0/utimes-alias-pending-recovery/alias/.", 0, 0);
              const bool opened = dot_fd >= 3 && FileSystem::KernelClose(dot_fd) == OK;
              return opened && std::filesystem::is_symlink(alias_pending_dir / "alias") &&
                     std::filesystem::is_directory(alias_pending_target) &&
                     !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0") &&
                     !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0.meta");
            }(),
        "open of a terminal dot reconciles a staged directory symlink recorded in the resolved "
        "directory");
  Check([&]() {
    std::error_code reset_error;
    std::filesystem::remove_all(alias_pending_dir, reset_error);
    std::filesystem::create_directories(alias_pending_dir);
    const int missing_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-alias-pending-recovery/alias/.", 0, 0);
    return missing_fd == Libs::LibKernel::KERNEL_ERROR_ENOENT;
  }(),
        "open of a terminal dot without a recovery record still reports ENOENT");
  Check(reset_alias_pending_fixture() &&
            [&]() {
              const int case_fd = FileSystem::KernelOpen(
                  "/savedata0/UTIMES-ALIAS-PENDING-RECOVERY/alias/.", 0, 0);
              const bool opened = case_fd >= 3 && FileSystem::KernelClose(case_fd) == OK;
              return opened &&
                     std::filesystem::is_symlink(alias_pending_dir / "alias") &&
                     std::filesystem::is_directory(alias_pending_target) &&
                     !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0") &&
                     !std::filesystem::exists(alias_pending_dir / ".kyty-rename-0.meta");
            }(),
        "case-variant recovery fallback resolves host components case-insensitively");
  std::filesystem::remove_all(alias_pending_dir);

  const auto staged_ops_dir = mount_root / "utimes-staged-ancestor-ops";
  const auto staged_ops_target = staged_ops_dir / "target-dir";
  const auto reset_staged_ops_fixture = [&]() {
    std::error_code reset_error;
    std::filesystem::remove_all(staged_ops_dir, reset_error);
    std::filesystem::create_directories(staged_ops_target / "subdir");
    std::filesystem::create_directories(staged_ops_target / "empty");
    Common::File child_file;
    if (!child_file.Create(staged_ops_target / "child")) {
      return false;
    }
    child_file.Close();
    return create_interrupted_rename_fixture(staged_ops_dir, "alias", "staged",
                                             staged_ops_target);
  };
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelUnlink("/savedata0/utimes-staged-ancestor-ops/alias/child") == OK &&
            !std::filesystem::exists(staged_ops_target / "child") &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            std::filesystem::is_directory(staged_ops_target) &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "unlink reconciles a staged ancestor directory symlink before removing the child");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelMkdir("/savedata0/utimes-staged-ancestor-ops/alias/newdir", 0777) ==
                OK &&
            std::filesystem::is_directory(staged_ops_target / "newdir") &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "mkdir reconciles a staged ancestor directory symlink before creating the directory");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelMkdir("/savedata0/utimes-staged-ancestor-ops/alias/subdir/.", 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EEXIST &&
            std::filesystem::is_directory(staged_ops_target / "subdir") &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "mkdir reconciles a staged ancestor for a directory-qualified path");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelMkdir(
                "/savedata0/utimes-staged-ancestor-ops/alias/missing-dir/.", 0777) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(staged_ops_target / "missing-dir"),
        "a genuinely missing directory-qualified mkdir target still reports ENOENT");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelStat("/savedata0/utimes-staged-ancestor-ops/alias/../source",
                                   &recovered_stat) == OK &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            std::filesystem::is_directory(staged_ops_target) &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "stat recovers a staged ancestor directory symlink used before parent traversal");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelOpen("/savedata0/utimes-staged-ancestor-ops/alias/../missing",
                                   0, 0) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "a missing file reached through a recovered parent traversal still reports ENOENT");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelRmdir("/savedata0/utimes-staged-ancestor-ops/alias/subdir") == OK &&
            !std::filesystem::exists(staged_ops_target / "subdir") &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "rmdir reconciles a staged ancestor directory symlink before removing the directory");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelRmdir("/savedata0/utimes-staged-ancestor-ops/alias/empty/") == OK &&
            !std::filesystem::exists(staged_ops_target / "empty") &&
            std::filesystem::is_symlink(staged_ops_dir / "alias") &&
            has_rename_recovery_artifact(staged_ops_dir) == false,
        "rmdir reconciles a staged ancestor for a directory-qualified path");
  Check(reset_staged_ops_fixture() &&
            FileSystem::KernelRmdir("/savedata0/utimes-staged-ancestor-ops/alias/missing-dir/") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(staged_ops_target / "missing-dir"),
        "a genuinely missing directory-qualified rmdir target still reports ENOENT");
  std::filesystem::remove_all(staged_ops_dir);

  const auto recovery_escape_dir = mount_root / "utimes-recovery-escape";
  const auto recovery_escape_target =
      mount_root.parent_path() / (mount_root.filename().string() + "-recovery-escape-target.dat");
  Common::File recovery_escape_file;
  Check(recovery_escape_file.Create(recovery_escape_target),
        "create recovery escape target fixture");
  uint32_t escape_written = 0;
  recovery_escape_file.Write("keep", 4, &escape_written);
  recovery_escape_file.Close();
  std::filesystem::create_directories(recovery_escape_dir);
  const auto escape_backup = recovery_escape_dir / ".kyty-rename-0";
  const auto escape_source = recovery_escape_dir / "source";
  const auto escape_meta = recovery_escape_dir / ".kyty-rename-0.meta";
  Common::File escape_source_file;
  Common::File escape_meta_file;
  std::error_code escape_error;
  std::filesystem::create_symlink(recovery_escape_target, escape_backup, escape_error);
  Check(!escape_error && escape_source_file.Create(escape_source) &&
            escape_meta_file.Create(escape_meta),
        "create interrupted rename symlink escape fixture");
  escape_source_file.Close();
  sys_file_identity_t escape_source_identity {};
  const bool escape_source_known =
      SysFileGetEntryIdentity(escape_source, escape_source_identity);
  sys_file_identity_t escape_backup_identity {};
  const bool escape_backup_identity_known =
      SysFileGetEntryIdentity(escape_backup, escape_backup_identity);
  const std::string escape_destination = "restored-escape-link";
  const std::string escape_source_string = Common::PathToString(escape_source);
  const std::string escape_meta_contents =
      "kyty-rename-v2\nstate=staged\nsource_identity=" +
      std::string(escape_source_known ? "1" : "0") + "\nsource_device=" +
      std::to_string(escape_source_identity.device) + "\nsource_inode=" +
      std::to_string(escape_source_identity.inode) + "\nbackup_identity=" +
      std::string(escape_backup_identity_known ? "1" : "0") + "\nbackup_device=" +
      std::to_string(escape_backup_identity.device) + "\nbackup_inode=" +
      std::to_string(escape_backup_identity.inode) + "\ndestination_length=" +
      std::to_string(escape_destination.size()) + "\nsource_length=" +
      std::to_string(escape_source_string.size()) + "\n" + escape_destination +
      escape_source_string;
  escape_meta_file.Write(escape_meta_contents.data(),
                         static_cast<uint32_t>(escape_meta_contents.size()),
                         &escape_written);
  escape_meta_file.Close();
  const std::string escape_guest =
      "/savedata0/utimes-recovery-escape/" + escape_destination;
  Check(FileSystem::KernelOpen(escape_guest.c_str(), 0x401, 0777) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat(escape_guest.c_str(), &recovered_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelTruncate(escape_guest.c_str(), 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelCheckReachability(escape_guest.c_str()) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::is_symlink(recovery_escape_dir / escape_destination) &&
            std::filesystem::file_size(recovery_escape_target) == 4,
        "recovery restores a symlink without following it outside the mount");
  std::filesystem::remove_all(recovery_escape_dir);
  std::filesystem::remove(recovery_escape_target, escape_error);

  // A source-directory pointer in A can reference (and append an unresolved record for) a
  // destination in B. Mutations of an unrelated file named like that destination in A must
  // still proceed, while mutations of the actual destination in B stay blocked.
  {
    const auto pointer_a = mount_root / "utimes-pointer-a";
    const auto pointer_b = mount_root / "utimes-pointer-b";
    Check(create_interrupted_rename_fixture(pointer_b, "save", "installing"),
          "create pointer target recovery fixture");
    const auto pointer_b_meta = pointer_b / ".kyty-rename-0.meta";
    {
      Common::File meta_read;
      std::string contents;
      const bool opened = meta_read.Open(pointer_b_meta, Common::File::Mode::Read);
      uint32_t bytes = 0;
      if (opened) {
        const auto size = meta_read.Size();
        contents.assign(static_cast<size_t>(size), '\0');
        meta_read.Read(contents.data(), static_cast<uint32_t>(size), &bytes);
        meta_read.Close();
      }
      const auto magic_end = contents.find('\n');
      Check(opened && bytes == contents.size() && magic_end != std::string::npos,
            "read pointer target recovery metadata");
      if (magic_end != std::string::npos) {
        contents.insert(magic_end + 1, "transaction=424242\n");
        Common::File meta_write;
        uint32_t written = 0;
        const bool created = meta_write.Create(pointer_b_meta);
        if (created) {
          meta_write.Write(contents.data(), static_cast<uint32_t>(contents.size()),
                           &written);
          meta_write.Close();
        }
        Check(created && written == contents.size(),
              "record transaction id in pointer target metadata");
      }
    }
    {
      Common::File pointer_b_destination;
      Check(pointer_b_destination.Create(pointer_b / "save"),
            "create foreign pointer target destination fixture");
      uint32_t written = 0;
      pointer_b_destination.Write("successor", 9, &written);
      pointer_b_destination.Close();
    }
    std::filesystem::remove(pointer_b / "source");
    std::filesystem::create_directories(pointer_a);
    const auto pointer_meta = pointer_a / ".kyty-rename-src-0.meta";
    {
      const std::string pointer_contents =
          "kyty-rename-pointer-v1\n424242\n" + Common::PathToString(pointer_b_meta);
      Common::File pointer_file;
      uint32_t written = 0;
      const bool created = pointer_file.Create(pointer_meta);
      if (created) {
        pointer_file.Write(pointer_contents.data(),
                           static_cast<uint32_t>(pointer_contents.size()), &written);
        pointer_file.Close();
      }
      Check(created && written == pointer_contents.size(),
            "create source-directory pointer fixture");
    }
    {
      Common::File pointer_a_save;
      Check(pointer_a_save.Create(pointer_a / "save"),
            "create unrelated same-named file in pointer directory");
      uint32_t written = 0;
      pointer_a_save.Write("unrelated", 9, &written);
      pointer_a_save.Close();
    }
    const auto pointer_b_backup = pointer_b / ".kyty-rename-0";
    Check(FileSystem::KernelUnlink("/savedata0/utimes-pointer-a/save") == OK &&
              !std::filesystem::exists(pointer_a / "save") &&
              std::filesystem::exists(pointer_meta) &&
              std::filesystem::is_regular_file(pointer_b / "save") &&
              std::filesystem::file_size(pointer_b / "save") == 9 &&
              std::filesystem::is_regular_file(pointer_b_backup) &&
              std::filesystem::exists(pointer_b_meta) &&
              has_quarantine_artifact(pointer_b) == false,
          "unresolved pointer destination in another directory does not block an unrelated "
          "target with the same name");
    Check(FileSystem::KernelUnlink("/savedata0/utimes-pointer-b/save") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
              FileSystem::KernelRename("/savedata0/utimes-pointer-b/save",
                                       "/savedata0/utimes-pointer-b/moved") ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(pointer_b / "save") &&
              std::filesystem::file_size(pointer_b / "save") == 9 &&
              !std::filesystem::exists(pointer_b / "moved") &&
              std::filesystem::is_regular_file(pointer_b_backup) &&
              std::filesystem::exists(pointer_b_meta) &&
              std::filesystem::exists(pointer_meta) &&
              has_quarantine_artifact(pointer_b) == false,
          "unresolved pointer destination still blocks mutations of its own target directory");
    std::filesystem::remove_all(pointer_a);
    std::filesystem::remove_all(pointer_b);
  }

  // A readable pointer target with a different transaction id must not block mutations in
  // the pointer's directory.
  {
    const auto mismatch_a = mount_root / "utimes-pointer-mismatch-a";
    const auto mismatch_b = mount_root / "utimes-pointer-mismatch-b";
    std::filesystem::create_directories(mismatch_a);
    std::filesystem::create_directories(mismatch_b);
    const auto mismatch_target = mismatch_b / ".kyty-rename-0.meta";
    {
      Common::File target;
      Check(target.Create(mismatch_target), "create mismatched pointer target record");
      const std::string target_contents =
          "kyty-rename-v2\nstate=staged\ntransaction=111\n"
          "destination_length=1\nsource_length=1\nds";
      uint32_t written = 0;
      target.Write(target_contents.data(), static_cast<uint32_t>(target_contents.size()),
                   &written);
      target.Close();
    }
    const auto mismatch_pointer = mismatch_a / ".kyty-rename-src-0.meta";
    {
      Common::File pointer_file;
      Check(pointer_file.Create(mismatch_pointer),
            "create mismatched transaction pointer fixture");
      const std::string pointer_contents = "kyty-rename-pointer-v1\n424242\n" +
                                           Common::PathToString(mismatch_target);
      uint32_t written = 0;
      pointer_file.Write(pointer_contents.data(),
                         static_cast<uint32_t>(pointer_contents.size()), &written);
      pointer_file.Close();
    }
    Common::File mismatch_unrelated;
    Check(mismatch_unrelated.Create(mismatch_a / "unrelated.dat"),
          "create unrelated file in mismatched transaction pointer directory");
    mismatch_unrelated.Close();
    Check(FileSystem::KernelUnlink("/savedata0/utimes-pointer-mismatch-a/unrelated.dat") ==
                OK &&
            !std::filesystem::exists(mismatch_a / "unrelated.dat") &&
            std::filesystem::exists(mismatch_pointer) &&
            std::filesystem::is_regular_file(mismatch_target),
          "readable pointer target with a different transaction id does not block "
          "mutations");
    std::filesystem::remove_all(mismatch_a);
    std::filesystem::remove_all(mismatch_b);
  }

#if defined(__linux__)
  if (geteuid() != 0) {
    const auto unreadable_a = mount_root / "utimes-pointer-unreadable-a";
    const auto unreadable_b = mount_root / "utimes-pointer-unreadable-b";
    std::filesystem::create_directories(unreadable_a);
    std::filesystem::create_directories(unreadable_b);
    const auto unreadable_target = unreadable_b / ".kyty-rename-0.meta";
    {
      Common::File target;
      Check(target.Create(unreadable_target),
            "create unreadable pointer target record");
      const std::string target_contents = "unreadable-target-record";
      uint32_t written = 0;
      target.Write(target_contents.data(), static_cast<uint32_t>(target_contents.size()),
                   &written);
      target.Close();
    }
    const auto unreadable_pointer = unreadable_a / ".kyty-rename-src-0.meta";
    {
      Common::File pointer_file;
      Check(pointer_file.Create(unreadable_pointer),
            "create unreadable target pointer fixture");
      const std::string pointer_contents = "kyty-rename-pointer-v1\n424242\n" +
                                           Common::PathToString(unreadable_target);
      uint32_t written = 0;
      pointer_file.Write(pointer_contents.data(),
                         static_cast<uint32_t>(pointer_contents.size()), &written);
      pointer_file.Close();
    }
    const auto unreadable_unrelated = unreadable_a / "unrelated.dat";
    {
      Common::File unrelated_file;
      Check(unrelated_file.Create(unreadable_unrelated),
            "create unrelated file beside unreadable pointer target");
      unrelated_file.Close();
    }
    std::error_code unreadable_error;
    std::filesystem::permissions(unreadable_target, std::filesystem::perms::none,
                                 std::filesystem::perm_options::replace, unreadable_error);
    const bool unreadable_ready = !unreadable_error;
    Check(unreadable_ready &&
              FileSystem::KernelUnlink(
                  "/savedata0/utimes-pointer-unreadable-a/unrelated.dat") ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              FileSystem::KernelRename(
                  "/savedata0/utimes-pointer-unreadable-a/unrelated.dat",
                  "/savedata0/utimes-pointer-unreadable-a/moved.dat") ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              FileSystem::KernelOpen(
                  "/savedata0/utimes-pointer-unreadable-a/created.dat", 0x202, 0666) ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(unreadable_unrelated) &&
              !std::filesystem::exists(unreadable_a / "moved.dat") &&
              !std::filesystem::exists(unreadable_a / "created.dat") &&
              std::filesystem::exists(unreadable_pointer) &&
              std::filesystem::exists(unreadable_target),
          "unreadable pointer target record retains the pointer and blocks directory "
          "mutations");
    std::filesystem::permissions(unreadable_target, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, unreadable_error);
    Check(FileSystem::KernelUnlink(
              "/savedata0/utimes-pointer-unreadable-a/unrelated.dat") == OK &&
              !std::filesystem::exists(unreadable_unrelated) &&
              std::filesystem::exists(unreadable_pointer) &&
              std::filesystem::exists(unreadable_target),
          "restoring pointer target readability stops blocking mismatched mutations");
    std::filesystem::remove_all(unreadable_a);
    std::filesystem::remove_all(unreadable_b);
  }
#endif

  // A writable outer mount must not authorize recovery inside a nested read-only mount: the
  // governing (most specific) guest mount is the read-only one, so a failed lookup leaves the
  // staged record, backup and metadata untouched instead of replaying them.
  {
    const auto nested_outer = mount_root / "utimes-nested-readonly-outer";
    const auto nested_dir = nested_outer / "nested";
    std::filesystem::create_directories(nested_dir / "child");
    Check(create_interrupted_rename_fixture(nested_dir, "nested-restored.dat", "staged"),
          "create nested read-only mount recovery fixture");
    Check(create_interrupted_rename_fixture(nested_outer / "outer-control",
                                             "restored-outer.dat", "staged"),
          "create outer writable mount control recovery fixture");
    FileSystem::Mount(nested_outer, "/utimesouter");
    FileSystem::Mount(nested_dir, "/utimesouter/nested", true);
    // A failed lookup beneath the nested read-only mount finds nested/child as the deepest
    // existing directory, so the ancestor walk would enumerate the nested directory itself if
    // the writable outer mount were selected instead of the governing read-only mount.
    Check(FileSystem::KernelCheckReachability("/utimesouter/nested/child/missing/.") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              FileSystem::KernelOpen("/utimesouter/nested/nested-restored.dat", 0, 0) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              std::filesystem::is_regular_file(nested_dir / ".kyty-rename-0") &&
              std::filesystem::exists(nested_dir / ".kyty-rename-0.meta") &&
              !std::filesystem::exists(nested_dir / "nested-restored.dat") &&
              std::filesystem::is_regular_file(nested_dir / "source"),
          "nested read-only mount blocks recovery of a staged record in its host directory");
    Check(FileSystem::KernelStat("/utimesouter/outer-control/restored-outer.dat",
                                 &recovered_stat) == OK &&
              std::filesystem::is_regular_file(nested_outer / "outer-control" /
                                               "restored-outer.dat") &&
              !std::filesystem::exists(nested_outer / "outer-control" / ".kyty-rename-0") &&
              !std::filesystem::exists(nested_outer / "outer-control" /
                                       ".kyty-rename-0.meta"),
          "writable outer mount still reconciles its own recovery records");
    FileSystem::Umount("/utimesouter/nested");
    FileSystem::Umount("/utimesouter");
    std::filesystem::remove_all(nested_outer);
  }

  // A writable outer alias must scan a nested read-only directory read-only and block mutations
  // that would destroy pending recovery evidence there.
  {
    const auto denied_outer = mount_root / "utimes-f1-outer";
    const auto denied_inner = denied_outer / "sub";
    const std::string denied_destination_name = "denied-destination.dat";
    Check(std::filesystem::create_directories(denied_inner) &&
              create_interrupted_rename_fixture(denied_inner, denied_destination_name,
                                                "installing"),
          "create writable-outer read-only-inner recovery fixture");
    std::error_code denied_error;
    std::filesystem::rename(denied_inner / "source",
                            denied_inner / denied_destination_name, denied_error);
    const bool denied_installed = !denied_error;
    Check(denied_installed && !denied_error,
          "install source at destination for denied recovery fixture");
    Common::File denied_unrelated_file;
    Check(denied_unrelated_file.Create(denied_inner / "unrelated.dat"),
          "create unrelated file for denied recovery fixture");
    denied_unrelated_file.Close();
    const auto denied_guest =
        std::string("/utimes-f1-outer/sub/") + denied_destination_name;
    const auto denied_rename_guest = std::string("/utimes-f1-outer/sub/moved.dat");
    FileSystem::Mount(denied_outer, "/utimes-f1-outer");
    FileSystem::Mount(denied_inner, "/utimes-f1-inner", true);
    const int denied_read_fd =
        FileSystem::KernelOpen("/utimes-f1-outer/sub/unrelated.dat", 0, 0);
    const bool denied_read_ok =
        denied_read_fd >= 3 && FileSystem::KernelClose(denied_read_fd) == OK;
    Check(denied_read_ok &&
              FileSystem::KernelUnlink(denied_guest.c_str()) ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              FileSystem::KernelRename(denied_guest.c_str(),
                                       denied_rename_guest.c_str()) ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(denied_inner / denied_destination_name) &&
              !std::filesystem::exists(denied_inner / "moved.dat") &&
              std::filesystem::is_regular_file(denied_inner / ".kyty-rename-0") &&
              std::filesystem::exists(denied_inner / ".kyty-rename-0.meta"),
          "denied recovery scan leaves pending installing evidence and blocks affected "
          "mutations through a writable alias");
    Check(FileSystem::KernelUnlink("/utimes-f1-outer/sub/unrelated.dat") == OK &&
              !std::filesystem::exists(denied_inner / "unrelated.dat") &&
              std::filesystem::is_regular_file(denied_inner / ".kyty-rename-0") &&
              std::filesystem::exists(denied_inner / ".kyty-rename-0.meta"),
          "denied recovery scanning still allows unrelated mutations");
    FileSystem::Umount("/utimes-f1-inner");
    Check(FileSystem::KernelStat(denied_guest.c_str(), &recovered_stat) == OK &&
              std::filesystem::is_regular_file(denied_inner / denied_destination_name) &&
              !std::filesystem::exists(denied_inner / ".kyty-rename-0") &&
              !std::filesystem::exists(denied_inner / ".kyty-rename-0.meta"),
          "writable reconciliation retires the installing record after the read-only nested "
          "mount is removed");
    FileSystem::Umount("/utimes-f1-outer");
    std::filesystem::remove_all(denied_outer);
  }

  // Ordinary file contents at a recovery-looking name inside a denied directory must not act
  // as recovery evidence: unrelated mutations still work through a writable outer alias and
  // the ordinary file itself remains guest-visible and deletable. Corrupt contents that do
  // carry a recovery-format header keep the conservative directory-wide blocker.
  {
    const auto ordinary_outer = mount_root / "utimes-f1-ordinary-outer";
    const auto ordinary_inner = ordinary_outer / "sub";
    std::filesystem::create_directories(ordinary_inner);
    const auto ordinary_meta = ordinary_inner / ".kyty-rename-notes.meta";
    {
      Common::File meta_file;
      Check(meta_file.Create(ordinary_meta),
            "create ordinary recovery-named file fixture");
      uint32_t written = 0;
      meta_file.Write("notes", 5, &written);
      meta_file.Close();
    }
    Common::File ordinary_unrelated_file;
    Check(ordinary_unrelated_file.Create(ordinary_inner / "unrelated.dat"),
          "create unrelated file beside ordinary recovery-named file");
    ordinary_unrelated_file.Close();
    Common::File ordinary_rename_file;
    Check(ordinary_rename_file.Create(ordinary_inner / "rename-source.dat"),
          "create rename source beside ordinary recovery-named file");
    ordinary_rename_file.Close();
    FileSystem::Mount(ordinary_outer, "/utimes-f1-ordinary-outer");
    FileSystem::Mount(ordinary_inner, "/utimes-f1-ordinary-inner", true);
    const int ordinary_fd =
        FileSystem::KernelOpen("/utimes-f1-ordinary-outer/sub/unrelated.dat", 0, 0);
    Check(ordinary_fd >= 3 && FileSystem::KernelClose(ordinary_fd) == OK,
          "ordinary recovery-named file does not block reading unrelated files through a "
          "writable alias");
    Check(FileSystem::KernelUnlink("/utimes-f1-ordinary-outer/sub/unrelated.dat") == OK &&
              !std::filesystem::exists(ordinary_inner / "unrelated.dat") &&
              std::filesystem::exists(ordinary_meta),
          "ordinary recovery-named file does not block unrelated unlink through a writable "
          "alias");
    Check(FileSystem::KernelRename("/utimes-f1-ordinary-outer/sub/rename-source.dat",
                                   "/utimes-f1-ordinary-outer/sub/renamed.dat") == OK &&
              !std::filesystem::exists(ordinary_inner / "rename-source.dat") &&
              std::filesystem::is_regular_file(ordinary_inner / "renamed.dat") &&
              std::filesystem::exists(ordinary_meta),
          "ordinary recovery-named file does not block rename through a writable alias");
    Check(FileSystem::KernelUnlink(
              "/utimes-f1-ordinary-outer/sub/.kyty-rename-notes.meta") == OK &&
              !std::filesystem::exists(ordinary_meta),
          "ordinary recovery-named file is guest-visible and deletable through a writable "
          "alias");
    FileSystem::Umount("/utimes-f1-ordinary-inner");
    FileSystem::Umount("/utimes-f1-ordinary-outer");
    std::filesystem::remove_all(ordinary_outer);
  }
  {
    const auto corrupt_outer = mount_root / "utimes-f1-corrupt-outer";
    const auto corrupt_inner = corrupt_outer / "sub";
    std::filesystem::create_directories(corrupt_inner);
    const auto corrupt_meta = corrupt_inner / ".kyty-rename-notes.meta";
    {
      Common::File meta_file;
      Check(meta_file.Create(corrupt_meta),
            "create corrupt recovery-format file fixture");
      const std::string corrupt_contents = "kyty-rename-v2\nstate=staged\n";
      uint32_t written = 0;
      meta_file.Write(corrupt_contents.data(),
                      static_cast<uint32_t>(corrupt_contents.size()), &written);
      meta_file.Close();
    }
    Common::File corrupt_unrelated_file;
    Check(corrupt_unrelated_file.Create(corrupt_inner / "unrelated.dat"),
          "create unrelated file beside corrupt recovery-format file");
    corrupt_unrelated_file.Close();
    FileSystem::Mount(corrupt_outer, "/utimes-f1-corrupt-outer");
    FileSystem::Mount(corrupt_inner, "/utimes-f1-corrupt-inner", true);
    Check(FileSystem::KernelUnlink("/utimes-f1-corrupt-outer/sub/unrelated.dat") ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(corrupt_inner / "unrelated.dat") &&
              std::filesystem::exists(corrupt_meta),
          "corrupt recovery-format header keeps blocking mutations through a writable "
          "alias");
    FileSystem::Umount("/utimes-f1-corrupt-inner");
    FileSystem::Umount("/utimes-f1-corrupt-outer");
    std::filesystem::remove_all(corrupt_outer);
  }

  // A staged directory symlink recorded in an ancestor directory that is denied by a nested
  // read-only mount must block mutations beneath its unresolved destination through the
  // writable outer mount, while unrelated entries still work and the record is replayed once
  // the read-only mount is removed.
  {
    const auto f1c_outer = mount_root / "utimes-f1c-outer";
    const auto f1c_pending = f1c_outer / "pending";
    const auto f1c_target = f1c_pending / "target-dir";
    std::filesystem::create_directories(f1c_target);
    Common::File f1c_source;
    Check(f1c_source.Create(f1c_outer / "source"), "create F1 ancestor rename source fixture");
    f1c_source.Close();
    Check(create_interrupted_rename_fixture(f1c_pending, "alias", "staged",
                                            std::filesystem::path("target-dir")),
          "create nested read-only staged directory symlink fixture");
    FileSystem::Mount(f1c_outer, "/utimes-f1c-outer");
    FileSystem::Mount(f1c_pending, "/utimes-f1c-locked", true);
    const auto f1c_artifacts_intact = [&]() {
      return std::filesystem::is_symlink(f1c_pending / ".kyty-rename-0") &&
             std::filesystem::exists(f1c_pending / ".kyty-rename-0.meta") &&
             std::filesystem::is_regular_file(f1c_pending / "source");
    };
    Check(f1c_artifacts_intact() &&
              !std::filesystem::exists(f1c_pending / "alias") &&
              FileSystem::KernelRename("/utimes-f1c-outer/source",
                                       "/utimes-f1c-outer/pending/alias/new") ==
                  Libs::LibKernel::KERNEL_ERROR_EIO &&
              std::filesystem::is_regular_file(f1c_outer / "source") &&
              !std::filesystem::exists(f1c_pending / "alias") &&
              f1c_artifacts_intact(),
          "rename beneath an unresolved denied-ancestor destination is refused");
    Check(FileSystem::KernelOpen("/utimes-f1c-outer/pending/alias/created.dat", 0x202,
                                 0666) ==
                Libs::LibKernel::KERNEL_ERROR_EIO &&
              !std::filesystem::exists(f1c_pending / "alias") &&
              !std::filesystem::exists(f1c_pending / "alias" / "created.dat") &&
              f1c_artifacts_intact(),
          "open creation beneath an unresolved denied-ancestor destination is refused");
    const int f1c_unrelated_fd = FileSystem::KernelOpen(
        "/utimes-f1c-outer/pending/unrelated.dat", 0x202, 0666);
    Check(f1c_unrelated_fd >= 3 && FileSystem::KernelClose(f1c_unrelated_fd) == OK &&
              std::filesystem::is_regular_file(f1c_pending / "unrelated.dat") &&
              f1c_artifacts_intact(),
          "unrelated creation beside the denied ancestor still works");
    Check(FileSystem::KernelUnlink("/utimes-f1c-outer/pending/unrelated.dat") == OK &&
              !std::filesystem::exists(f1c_pending / "unrelated.dat") &&
              f1c_artifacts_intact(),
          "unrelated unlink beside the denied ancestor still works");
    FileSystem::Umount("/utimes-f1c-locked");
    Check(FileSystem::KernelStat("/utimes-f1c-outer/pending/alias", &recovered_stat) == OK &&
              std::filesystem::is_symlink(f1c_pending / "alias") &&
              std::filesystem::is_directory(f1c_target) &&
              !std::filesystem::exists(f1c_pending / ".kyty-rename-0") &&
              !std::filesystem::exists(f1c_pending / ".kyty-rename-0.meta"),
          "writable reconciliation restores the staged directory symlink after the read-only "
          "mount is removed");
    FileSystem::Umount("/utimes-f1c-outer");
    std::filesystem::remove_all(f1c_outer);
  }

  // Creation decisions stay correct when recovery records are present: O_CREAT without
  // O_TRUNC keeps existing contents, O_CREAT|O_EXCL reports EEXIST, outward symlinks stay
  // rejected, and ordinary staged recovery still restores and retires its metadata.
  {
    const auto f2_flags_dir = mount_root / "utimes-f2-open-flags";
    std::filesystem::create_directories(f2_flags_dir);
    const auto f2_existing = f2_flags_dir / "existing.dat";
    {
      Common::File existing;
      Check(existing.Create(f2_existing), "create existing F2 open fixture");
      uint32_t written = 0;
      existing.Write("keep", 4, &written);
      existing.Close();
    }
    const int f2_creat_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-f2-open-flags/existing.dat", 0x202, 0666);
    Check(f2_creat_fd >= 3 && FileSystem::KernelClose(f2_creat_fd) == OK &&
              std::filesystem::is_regular_file(f2_existing) &&
              std::filesystem::file_size(f2_existing) == 4,
          "O_CREAT without O_TRUNC preserves an existing regular file");
    Check(FileSystem::KernelOpen("/savedata0/utimes-f2-open-flags/existing.dat", 0xa02,
                                 0666) == Libs::LibKernel::KERNEL_ERROR_EEXIST &&
              std::filesystem::file_size(f2_existing) == 4,
          "O_CREAT with O_EXCL reports EEXIST for an existing regular file");
    const int f2_create_new_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-f2-open-flags/new.dat", 0x202, 0666);
    Check(f2_create_new_fd >= 3 && FileSystem::KernelClose(f2_create_new_fd) == OK &&
              std::filesystem::is_regular_file(f2_flags_dir / "new.dat"),
          "O_CREAT still creates a missing regular file");
    const int f2_trunc_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-f2-open-flags/existing.dat", 0x602, 0666);
    Check(f2_trunc_fd >= 3 && FileSystem::KernelClose(f2_trunc_fd) == OK &&
              std::filesystem::is_regular_file(f2_existing) &&
              std::filesystem::file_size(f2_existing) == 0,
          "O_CREAT with O_TRUNC truncates an existing regular file");
    {
      Common::File rewrite;
      Check(rewrite.Open(f2_existing, Common::File::Mode::ReadWrite),
            "reopen F2 open fixture for write");
      uint32_t written = 0;
      rewrite.Write("keep", 4, &written);
      rewrite.Close();
    }
    const auto f2_outside = mount_root.parent_path() /
                            (mount_root.filename().string() + "-utimes-open-outside.dat");
    {
      Common::File outside_fixture;
      Check(outside_fixture.Create(f2_outside), "create F2 open escape target fixture");
      uint32_t written = 0;
      outside_fixture.Write("safe", 4, &written);
      outside_fixture.Close();
    }
    std::error_code f2_link_error;
    const auto f2_outside_link = f2_flags_dir / "outward-link";
    std::filesystem::create_symlink(f2_outside, f2_outside_link, f2_link_error);
    Check(!f2_link_error &&
              FileSystem::KernelOpen("/savedata0/utimes-f2-open-flags/outward-link", 0x202,
                                     0666) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              std::filesystem::is_symlink(f2_outside_link) &&
              std::filesystem::file_size(f2_outside) == 4,
          "O_CREAT through an outward symlink is rejected and leaves the outside target "
          "untouched");
    std::filesystem::remove(f2_outside_link, f2_link_error);
    std::filesystem::remove(f2_outside, f2_link_error);
#ifndef _WIN32
    const auto f2_outside_dangling =
        mount_root.parent_path() /
        (mount_root.filename().string() + "-utimes-open-outside-dangling.dat");
    std::filesystem::remove(f2_outside_dangling, f2_link_error);
    const auto f2_outside_dangling_link = f2_flags_dir / "outward-dangling";
    std::filesystem::create_symlink(f2_outside_dangling, f2_outside_dangling_link,
                                    f2_link_error);
    Check(!f2_link_error &&
              FileSystem::KernelOpen("/savedata0/utimes-f2-open-flags/outward-dangling",
                                     0x202, 0666) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              !std::filesystem::exists(f2_outside_dangling) &&
              std::filesystem::is_symlink(f2_outside_dangling_link),
          "O_CREAT through an outward dangling symlink is rejected and creates nothing");
    std::filesystem::remove(f2_outside_dangling_link, f2_link_error);

    const auto f2_inside_dangling_target = f2_flags_dir / "created-via-dangling.dat";
    const auto f2_inside_dangling_link = f2_flags_dir / "inward-dangling";
    std::filesystem::remove(f2_inside_dangling_target, f2_link_error);
    std::filesystem::create_symlink(f2_inside_dangling_target, f2_inside_dangling_link,
                                    f2_link_error);
    const int f2_inside_dangling_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-f2-open-flags/inward-dangling", 0x202, 0666);
    Check(!f2_link_error && f2_inside_dangling_fd >= 3 &&
              FileSystem::KernelClose(f2_inside_dangling_fd) == OK &&
              std::filesystem::is_regular_file(f2_inside_dangling_target) &&
              std::filesystem::is_symlink(f2_inside_dangling_link),
          "O_CREAT through an inward dangling symlink creates the inside target");
    std::filesystem::remove(f2_inside_dangling_link, f2_link_error);
    std::filesystem::remove(f2_inside_dangling_target, f2_link_error);
#endif
    std::filesystem::remove_all(f2_flags_dir);

    const auto f2_recover_dir = mount_root / "utimes-f2-open-recovery";
    Check(create_interrupted_rename_fixture(f2_recover_dir, "restored.dat", "staged"),
          "create F2 normal staged file recovery fixture");
    const int f2_recovery_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-f2-open-recovery/restored.dat", 0x202, 0666);
    Check(f2_recovery_fd >= 3 && FileSystem::KernelClose(f2_recovery_fd) == OK &&
              std::filesystem::is_regular_file(f2_recover_dir / "restored.dat") &&
              std::filesystem::file_size(f2_recover_dir / "restored.dat") == 1 &&
              !std::filesystem::exists(f2_recover_dir / ".kyty-rename-0") &&
              !std::filesystem::exists(f2_recover_dir / ".kyty-rename-0.meta"),
          "O_CREAT open reconciles a staged regular file without truncating it");
    std::filesystem::remove_all(f2_recover_dir);

    const auto f2_alias_dir = mount_root / "utimes-f2-open-alias";
    const auto f2_alias_target = f2_alias_dir / "target-dir";
    std::filesystem::create_directories(f2_alias_target);
    Check(create_interrupted_rename_fixture(f2_alias_dir, "alias", "staged",
                                            f2_alias_target),
          "create F2 staged directory symlink open fixture");
    const int f2_alias_fd = FileSystem::KernelOpen(
        "/savedata0/utimes-f2-open-alias/alias/created.dat", 0x202, 0666);
    Check(f2_alias_fd >= 3 && FileSystem::KernelClose(f2_alias_fd) == OK &&
              std::filesystem::is_symlink(f2_alias_dir / "alias") &&
              std::filesystem::is_regular_file(f2_alias_target / "created.dat") &&
              !std::filesystem::exists(f2_alias_dir / ".kyty-rename-0") &&
              !std::filesystem::exists(f2_alias_dir / ".kyty-rename-0.meta"),
          "O_CREAT open reconciles a staged directory symlink and creates in its target");
    std::filesystem::remove_all(f2_alias_dir);
  }

  // A read-only lookup caches clean directories, but a mutation guard must still full-scan
  // and block recovery evidence created later by another host process.
  {
    const auto cache_dir = mount_root / "utimes-clean-cache-dir";
    std::filesystem::create_directories(cache_dir);
    const auto cache_existing = cache_dir / "existing.dat";
    {
      Common::File existing;
      Check(existing.Create(cache_existing), "create clean-cache lookup fixture");
      existing.Close();
    }
    const int cache_lookup_fd =
        FileSystem::KernelOpen("/savedata0/utimes-clean-cache-dir/existing.dat", 0, 0);
    Check(cache_lookup_fd >= 3 && FileSystem::KernelClose(cache_lookup_fd) == OK,
          "clean lookup populates the recovery directory cache");
    Check(create_interrupted_rename_fixture(cache_dir, "blocked-dir", "rolling_back"),
          "create later host recovery fixture in cached clean directory");
    std::filesystem::create_directories(cache_dir / "blocked-dir");
    Check(FileSystem::KernelOpen("/savedata0/utimes-clean-cache-dir/blocked-dir/created.dat",
                                 0x202, 0666) == Libs::LibKernel::KERNEL_ERROR_EIO &&
              !std::filesystem::exists(cache_dir / "blocked-dir" / "created.dat") &&
              std::filesystem::is_regular_file(cache_dir / ".kyty-rename-0") &&
              std::filesystem::exists(cache_dir / ".kyty-rename-0.meta"),
          "mutation guard full-scans despite a cached-clean lookup and creates nothing");
    std::filesystem::remove_all(cache_dir);
  }

#ifndef _WIN32
  {
    const auto dotdot_dir = mount_root / "utimes-symlink-dotdot";
    const auto dotdot_hop = dotdot_dir / "hop";
    const auto dotdot_alias = dotdot_dir / "alias";
    const auto dotdot_root_victim = dotdot_dir / "victim";
    const auto dotdot_nested_victim = dotdot_dir / "sub" / "victim";
    std::filesystem::create_directories(dotdot_dir / "sub" / "dir");
    std::error_code dotdot_error;
    std::filesystem::create_directory_symlink(std::filesystem::path("sub") / "dir",
                                              dotdot_hop, dotdot_error);
    if (!dotdot_error) {
      std::filesystem::create_symlink(std::filesystem::path("hop") / ".." / "victim",
                                      dotdot_alias, dotdot_error);
    }
    Common::File dotdot_root_file;
    Common::File dotdot_nested_file;
    Check(!dotdot_error && dotdot_root_file.Create(dotdot_root_victim) &&
              dotdot_nested_file.Create(dotdot_nested_victim),
          "create symlink dotdot resolution fixtures");
    uint32_t dotdot_written = 0;
    dotdot_root_file.Write("root", 4, &dotdot_written);
    dotdot_root_file.Close();
    dotdot_nested_file.Write("nested", 6, &dotdot_written);
    dotdot_nested_file.Close();
    const int dotdot_fd =
        FileSystem::KernelOpen("/savedata0/utimes-symlink-dotdot/alias", 0x401, 0666);
    Check(dotdot_fd >= 3 && FileSystem::KernelClose(dotdot_fd) == OK &&
              std::filesystem::file_size(dotdot_root_victim) == 4 &&
              std::filesystem::file_size(dotdot_nested_victim) == 0,
          "a symlink target resolves directory symlinks before applying parent traversal");
    std::filesystem::remove_all(dotdot_dir);
  }
  {
    const auto canceled_dir = mount_root / "utimes-symlink-canceled";
    const auto canceled_alias = canceled_dir / "alias";
    const auto canceled_victim = canceled_dir / "victim";
    std::filesystem::create_directories(canceled_dir);
    std::error_code canceled_error;
    std::filesystem::create_symlink(std::filesystem::path("missing") / ".." / "victim",
                                    canceled_alias, canceled_error);
    Common::File canceled_file;
    Check(!canceled_error && canceled_file.Create(canceled_victim),
          "create symlink canceled-component fixture");
    uint32_t canceled_written = 0;
    canceled_file.Write("keep", 4, &canceled_written);
    canceled_file.Close();
    Check(FileSystem::KernelOpen("/savedata0/utimes-symlink-canceled/alias", 0x401, 0777) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::file_size(canceled_victim) == 4,
          "a symlink target cannot cancel a missing component before parent traversal");
    std::filesystem::create_directories(canceled_dir / "missing");
    const int canceled_fd =
        FileSystem::KernelOpen("/savedata0/utimes-symlink-canceled/alias", 0x401, 0777);
    Check(canceled_fd >= 3 && FileSystem::KernelClose(canceled_fd) == OK &&
              std::filesystem::file_size(canceled_victim) == 0,
          "a symlink target with an existing parent traversal component resolves normally");
    std::filesystem::remove_all(canceled_dir);
  }
#endif

  // A host without no-replace rename and hard links still supports plain rename for new names
  // and staged overwrites.
  {
    const auto fault_dir = mount_root / "utimes-no-atomic-primitive";
    std::filesystem::create_directories(fault_dir);
    Common::File fault_source;
    Check(fault_source.Create(fault_dir / "source.dat"),
          "create no-atomic-primitive rename source fixture");
    uint32_t fault_written = 0;
    fault_source.Write("new-name", 8, &fault_written);
    fault_source.Close();
    Common::File fault_destination;
    Check(fault_destination.Create(fault_dir / "destination.dat"),
          "create no-atomic-primitive rename destination fixture");
    fault_destination.Write("old", 3, &fault_written);
    fault_destination.Close();
    const auto read_fault_contents = [](const std::filesystem::path& path) {
      Common::File file(path, Common::File::Mode::Read);
      if (file.IsInvalid()) {
        return std::string();
      }
      const auto data = file.ReadWholeBuffer();
      if (data.empty()) {
        return std::string();
      }
      return std::string(reinterpret_cast<const char*>(data.data()), data.size());
    };
    SysFileInjectRenameNoReplaceFaultForTests(EINVAL, EOPNOTSUPP);
    const bool fault_new_name_ok =
        FileSystem::KernelRename("/savedata0/utimes-no-atomic-primitive/source.dat",
                                 "/savedata0/utimes-no-atomic-primitive/renamed.dat") == OK &&
        !std::filesystem::exists(fault_dir / "source.dat") &&
        read_fault_contents(fault_dir / "renamed.dat") == "new-name" &&
        has_rename_recovery_artifact(fault_dir) == false;
    const bool fault_overwrite_ok =
        FileSystem::KernelRename("/savedata0/utimes-no-atomic-primitive/renamed.dat",
                                 "/savedata0/utimes-no-atomic-primitive/destination.dat") == OK &&
        !std::filesystem::exists(fault_dir / "renamed.dat") &&
        read_fault_contents(fault_dir / "destination.dat") == "new-name" &&
        has_rename_recovery_artifact(fault_dir) == false;
    SysFileInjectRenameNoReplaceFaultForTests(0, 0);
    Check(fault_new_name_ok && fault_overwrite_ok,
          "renames work when the host supports neither no-replace rename nor hard links");
    std::filesystem::remove_all(fault_dir);
  }

  // A longer symlink spelling of the same backing directory must not decide mount
  // governance: mounts are ranked by their canonical root.
  {
    const auto rank_root = mount_root / "utimes-rank-alias";
    const auto rank_real = rank_root / "r";
    const auto rank_nested = rank_real / "n";
    std::filesystem::create_directories(rank_nested);
    std::error_code rank_error;
    std::filesystem::create_directory_symlink(rank_real,
                                              rank_root / "long-readonly-alias", rank_error);
    Check(!rank_error &&
              create_interrupted_rename_fixture(rank_nested, "rank-restored.dat", "staged"),
          "create long read-only alias and nested writable mount recovery fixture");
    FileSystem::Mount(rank_root / "long-readonly-alias", "/utimesrankalias", true);
    FileSystem::Mount(rank_nested, "/utimesranknested");
    Check(FileSystem::KernelStat("/utimesranknested/rank-restored.dat", &recovered_stat) == OK &&
              std::filesystem::is_regular_file(rank_nested / "rank-restored.dat") &&
              std::filesystem::file_size(rank_nested / "rank-restored.dat") == 1 &&
              !std::filesystem::exists(rank_nested / ".kyty-rename-0") &&
              !std::filesystem::exists(rank_nested / ".kyty-rename-0.meta"),
          "a longer read-only alias does not outrank a nested writable mount for recovery");
    FileSystem::Umount("/utimesranknested");
    FileSystem::Umount("/utimesrankalias");
    std::filesystem::remove_all(rank_root);
  }
  {
    const auto rank_reverse_root = mount_root / "utimes-rank-reverse";
    const auto rank_reverse_real = rank_reverse_root / "r";
    const auto rank_reverse_nested = rank_reverse_real / "n";
    std::filesystem::create_directories(rank_reverse_nested);
    std::error_code rank_reverse_error;
    std::filesystem::create_directory_symlink(rank_reverse_real,
                                              rank_reverse_root / "long-writable-alias",
                                              rank_reverse_error);
    Check(!rank_reverse_error &&
              create_interrupted_rename_fixture(rank_reverse_nested, "rank-blocked.dat",
                                                "staged"),
          "create long writable alias and nested read-only mount recovery fixture");
    FileSystem::Mount(rank_reverse_root / "long-writable-alias", "/utimesrankwritable");
    FileSystem::Mount(rank_reverse_nested, "/utimesrankreadonly", true);
    Check(FileSystem::KernelStat("/utimesrankwritable/n/rank-blocked.dat",
                                 &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              FileSystem::KernelOpen("/utimesrankwritable/n/rank-blocked.dat", 0, 0) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              FileSystem::KernelStat("/utimesrankreadonly/rank-blocked.dat",
                                     &recovered_stat) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              std::filesystem::is_regular_file(rank_reverse_nested / ".kyty-rename-0") &&
              std::filesystem::exists(rank_reverse_nested / ".kyty-rename-0.meta") &&
              !std::filesystem::exists(rank_reverse_nested / "rank-blocked.dat"),
          "a longer writable alias does not authorize recovery inside a nested read-only "
          "mount");
    FileSystem::Umount("/utimesrankreadonly");
    FileSystem::Umount("/utimesrankwritable");
    std::filesystem::remove_all(rank_reverse_root);
  }

  // An unrelated mount whose host root cannot be canonicalized must not block mutations in
  // every other mount.
  {
    const auto unavailable_parent = mount_root / "utimes-f2-unavailable-parent";
    const auto unavailable_addon = unavailable_parent / "addon";
    std::filesystem::create_directories(unavailable_addon);
    const auto unavailable_unrelated = mount_root / "utimes-f2-unrelated.dat";
    {
      Common::File unrelated_file;
      Check(unrelated_file.Create(unavailable_unrelated),
            "create unrelated file for unavailable mount fixture");
      unrelated_file.Close();
    }
    FileSystem::Mount(unavailable_addon, "/utimesf2unavail");
#if defined(__linux__)
    if (geteuid() != 0) {
      std::error_code unavailable_error;
      std::filesystem::permissions(unavailable_parent, std::filesystem::perms::none,
                                   std::filesystem::perm_options::replace,
                                   unavailable_error);
      std::error_code probe_error;
      (void)std::filesystem::weakly_canonical(unavailable_addon, probe_error);
      const bool parent_inaccessible = !unavailable_error && probe_error;
      const auto result = parent_inaccessible
                              ? FileSystem::KernelUnlink("/savedata0/utimes-f2-unrelated.dat")
                              : OK;
      std::filesystem::permissions(unavailable_parent,
                                   std::filesystem::perms::owner_all,
                                   std::filesystem::perm_options::replace,
                                   unavailable_error);
      Check(parent_inaccessible && result == OK &&
                !std::filesystem::exists(unavailable_unrelated),
            "an inaccessible unrelated mount does not block unlink in another mount");
    }
#endif
    FileSystem::Umount("/utimesf2unavail");
    std::filesystem::remove_all(unavailable_parent);
    std::filesystem::remove(unavailable_unrelated);
  }

  // An unavailable nested read-only mount still yields Unknown for paths inside the
  // canonical root recorded at mount time, even through a writable outer mount.
  {
    const auto loop_root = mount_root / "utimes-f2-loop";
    const auto loop_real = loop_root / "r";
    const auto loop_nested = loop_real / "n";
    std::filesystem::create_directories(loop_nested);
    const auto loop_alias = loop_root / "mountlink";
    const auto loop_target = loop_nested / "target.dat";
    std::error_code loop_error;
    std::filesystem::create_directory_symlink(loop_nested, loop_alias, loop_error);
    {
      Common::File target_file;
      Check(!loop_error && target_file.Create(loop_target),
            "create unavailable nested read-only mount fixture");
      target_file.Close();
    }
    if (!loop_error) {
      FileSystem::Mount(loop_alias, "/utimesf2readonly", true);
      std::filesystem::remove(loop_alias, loop_error);
      std::filesystem::create_symlink(loop_alias, loop_alias, loop_error);
      const bool loop_ready = !loop_error;
      Check(loop_ready &&
                FileSystem::KernelUnlink(
                    "/savedata0/utimes-f2-loop/r/n/target.dat") ==
                    Libs::LibKernel::KERNEL_ERROR_EIO &&
                std::filesystem::is_regular_file(loop_target),
            "an unavailable nested read-only mount still blocks mutations beneath its "
            "recorded canonical root");
      FileSystem::Umount("/utimesf2readonly");
      std::filesystem::remove(loop_alias, loop_error);
      Check(FileSystem::KernelUnlink("/savedata0/utimes-f2-loop/r/n/target.dat") == OK &&
                !std::filesystem::exists(loop_target),
            "removing the unavailable nested read-only mount allows the mutation");
    }
    std::filesystem::remove_all(loop_root);
  }

  // Recovery fallback must follow ResolvePath's symlink-aware component walk: parent
  // traversal after a directory symlink stays in read-only mount A and must not select the
  // writable mount B named later by the raw path.
  {
    const auto symlink_a = mount_root / "utimes-f5-a";
    const auto symlink_b = mount_root / "utimes-f5-b";
    const auto symlink_a_dir = symlink_a / "sub" / "dir";
    std::filesystem::create_directories(symlink_a_dir);
    std::filesystem::create_directories(symlink_b);
    std::error_code symlink_error;
    std::filesystem::create_directory_symlink(symlink_a_dir, symlink_a / "link",
                                              symlink_error);
    Check(!symlink_error &&
              create_interrupted_rename_fixture(symlink_b, "missing", "staged"),
          "create symlink-aware cross-mount recovery fixtures");
    if (!symlink_error) {
      FileSystem::Mount(symlink_a, "/utimes-symlink-a", true);
      FileSystem::Mount(symlink_b, "/utimes-symlink-b");
      Check(FileSystem::KernelCheckReachability(
                "/utimes-symlink-a/link/../../utimes-symlink-b/missing/.") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
                !std::filesystem::exists(symlink_b / "missing") &&
                std::filesystem::is_regular_file(symlink_b / ".kyty-rename-0") &&
                std::filesystem::exists(symlink_b / ".kyty-rename-0.meta") &&
                std::filesystem::is_regular_file(symlink_b / "source"),
            "recovery fallback follows directory symlink parent traversal and does not "
            "replay the writable mount");
      FileSystem::Umount("/utimes-symlink-b");
      FileSystem::Umount("/utimes-symlink-a");
    }
    std::filesystem::remove_all(symlink_a);
    std::filesystem::remove_all(symlink_b);
  }

  // With a writable governing mount A, the same walk reconciles A's records and leaves B
  // untouched.
  {
    const auto symlink_aw = mount_root / "utimes-f5-wa";
    const auto symlink_bw = mount_root / "utimes-f5-wb";
    const auto symlink_aw_dir = symlink_aw / "sub" / "dir";
    std::filesystem::create_directories(symlink_aw_dir);
    std::filesystem::create_directories(symlink_bw);
    std::error_code symlink_error;
    std::filesystem::create_directory_symlink(symlink_aw_dir, symlink_aw / "link",
                                              symlink_error);
    Check(!symlink_error &&
              create_interrupted_rename_fixture(symlink_aw, "a-restored.dat", "staged") &&
              create_interrupted_rename_fixture(symlink_bw, "missing", "staged"),
          "create writable symlink-aware cross-mount recovery fixtures");
    if (!symlink_error) {
      FileSystem::Mount(symlink_aw, "/utimes-symlink-wa");
      FileSystem::Mount(symlink_bw, "/utimes-symlink-wb");
      Check(FileSystem::KernelCheckReachability(
                "/utimes-symlink-wa/link/../../utimes-symlink-wb/missing/.") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
                std::filesystem::is_regular_file(symlink_aw / "a-restored.dat") &&
                !std::filesystem::exists(symlink_aw / ".kyty-rename-0") &&
                !std::filesystem::exists(symlink_aw / ".kyty-rename-0.meta") &&
                !std::filesystem::exists(symlink_bw / "missing") &&
                std::filesystem::is_regular_file(symlink_bw / ".kyty-rename-0") &&
                std::filesystem::exists(symlink_bw / ".kyty-rename-0.meta") &&
                std::filesystem::is_regular_file(symlink_bw / "source"),
            "recovery fallback reconciles its governing writable mount without replaying "
            "the other mount");
      FileSystem::Umount("/utimes-symlink-wb");
      FileSystem::Umount("/utimes-symlink-wa");
    }
    std::filesystem::remove_all(symlink_aw);
    std::filesystem::remove_all(symlink_bw);
  }

  const auto unlink_alias = mount_root / "utimes-unlink-alias";
  std::filesystem::create_symlink(mutation_target, unlink_alias, link_error);
  if (!link_error) {
    Check(FileSystem::KernelUnlink("/savedata0/utimes-unlink-alias") == OK &&
              !std::filesystem::exists(unlink_alias) &&
              std::filesystem::is_regular_file(mutation_target),
          "unlink removes the named symlink instead of its target");
  }
  const auto outside_unlink_alias = mount_root / "utimes-outside-unlink";
  std::filesystem::create_symlink(outside, outside_unlink_alias, link_error);
  if (!link_error) {
    Check(FileSystem::KernelUnlink("/savedata0/utimes-outside-unlink") == OK &&
              !std::filesystem::exists(outside_unlink_alias) &&
              std::filesystem::exists(outside),
          "unlink removes an in-mount symlink pointing outside without affecting its target");
  }
  const auto rename_alias = mount_root / "utimes-rename-alias";
  const auto rename_destination = mount_root / "utimes-rename-destination";
  std::filesystem::create_symlink(mutation_target, rename_alias, link_error);
  if (!link_error) {
    Check(FileSystem::KernelRename("/savedata0/utimes-rename-alias",
                                   "/savedata0/utimes-rename-destination") == OK &&
              !std::filesystem::exists(rename_alias) &&
              std::filesystem::is_symlink(rename_destination) &&
              std::filesystem::is_regular_file(mutation_target),
          "rename moves the named symlink instead of its target");
    std::filesystem::remove(rename_destination, link_error);
  }
  const auto dangling_alias = mount_root / "utimes-rename-dangling";
  const auto dangling_destination = mount_root / "utimes-rename-dangling-destination";
  std::filesystem::create_symlink(mount_root / "utimes-missing-target",
                                  dangling_alias, link_error);
  if (!link_error) {
    Check(FileSystem::KernelRename("/savedata0/utimes-rename-dangling",
                                   "/savedata0/utimes-rename-dangling") == OK &&
              std::filesystem::is_symlink(dangling_alias),
          "rename of an identical dangling symlink is a no-op");
    Check(FileSystem::KernelRename("/savedata0/utimes-rename-dangling",
                                   "/savedata0/utimes-rename-dangling-destination") == OK &&
              std::filesystem::symlink_status(dangling_alias).type() ==
                  std::filesystem::file_type::not_found &&
              std::filesystem::is_symlink(dangling_destination),
          "rename moves a dangling source symlink as a directory entry");
    std::filesystem::remove(dangling_destination, link_error);
  }
  const auto rmdir_target = mount_root / "utimes-rmdir-target";
  std::filesystem::create_directories(rmdir_target);
  const auto rmdir_alias = mount_root / "utimes-rmdir-alias";
  std::filesystem::create_directory_symlink(rmdir_target, rmdir_alias, link_error);
  if (!link_error) {
    Check(FileSystem::KernelMkdir("/savedata0/utimes-rmdir-alias/", 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EEXIST &&
              FileSystem::KernelUnlink("/savedata0/utimes-rmdir-alias/") != OK &&
              FileSystem::KernelUnlink("/savedata0/utimes-rmdir-alias/.") != OK &&
              std::filesystem::is_symlink(rmdir_alias) &&
              std::filesystem::is_directory(rmdir_target),
          "mkdir reports and unlink rejects directory-qualified symlink paths");
    Check(FileSystem::KernelRmdir("/savedata0/utimes-rmdir-alias") ==
                Libs::LibKernel::KERNEL_ERROR_ENOTDIR &&
              std::filesystem::is_symlink(rmdir_alias) &&
              std::filesystem::is_directory(rmdir_target),
          "rmdir rejects a symlink to an empty directory");
    std::filesystem::remove(rmdir_alias, link_error);
  }
  std::filesystem::remove(rmdir_target, link_error);
  // rmdir busy uses the resolved mount, not the lexical guest path: a symlink followed by
  // ".." can resolve inside an outer mount while the normalized spelling names a nested mount.
  const auto rmdir_busy_outer = mount_root / "utimes-rmdir-busy-outer";
  const auto rmdir_busy_nested = rmdir_busy_outer / "sub" / "nested";
  std::filesystem::create_directories(rmdir_busy_nested);
  std::filesystem::create_directories(rmdir_busy_outer / "sub" / "dir");
  std::error_code busy_link_error;
  std::filesystem::create_directory_symlink(rmdir_busy_outer / "sub" / "dir",
                                            rmdir_busy_outer / "link", busy_link_error);
  if (!busy_link_error) {
    FileSystem::Mount(rmdir_busy_outer, "/utimesrmdirouter");
    FileSystem::Mount(rmdir_busy_nested, "/utimesrmdirouter/nested");
    Check(FileSystem::KernelRmdir("/utimesrmdirouter/link/../nested") == OK &&
              !std::filesystem::exists(rmdir_busy_nested) &&
              FileSystem::KernelRmdir("/utimesrmdirouter/sub/../nested") ==
                  Libs::LibKernel::KERNEL_ERROR_EBUSY &&
              FileSystem::KernelRmdir("/utimesrmdirouter/link/../nested/..") ==
                  Libs::LibKernel::KERNEL_ERROR_EINVAL,
          "rmdir busy check follows the resolved mount rather than the lexical path");
    FileSystem::Umount("/utimesrmdirouter/nested");
    FileSystem::Umount("/utimesrmdirouter");
  }
  std::filesystem::remove_all(rmdir_busy_outer);
  Check(Common::File::DeleteFile(mutation_target), "remove symlink mutation fixtures");
#endif
  Check(Common::File::DeleteFile(outside), "remove outside utimes fixture");

  const Kernel::KernelTimeval overflow_access[2] {{10413792000, 123456}, {1700000000, 0}};
  const Kernel::KernelTimeval overflow_modify[2] {{1600000000, 0}, {10413792000, 0}};
  const Kernel::KernelTimeval overflow_low[2] {{-9223372038, 0}, {1700000000, 0}};
  const Kernel::KernelTimeval overflow_low_usec[2] {{-9223372037, 145224},
                                                   {1700000000, 0}};
  Check(utimes(Path, overflow_access) == Kernel::KERNEL_ERROR_EOVERFLOW &&
            utimes(Path, overflow_modify) == Kernel::KERNEL_ERROR_EOVERFLOW &&
            utimes(Path, overflow_low) == Kernel::KERNEL_ERROR_EOVERFLOW &&
            utimes(Path, overflow_low_usec) == Kernel::KERNEL_ERROR_EOVERFLOW &&
            FileSystem::KernelStat(Path, &stat) == OK && stat.st_atim.tv_sec == 1600000000 &&
            stat.st_atim.tv_nsec == 123456000 && stat.st_mtim.tv_sec == 1700000000 &&
            stat.st_mtim.tv_nsec == 654321000,
        "sceKernelUtimes rejects timestamps that do not fit the stat readback");

  constexpr char DirPath[] = "/savedata0/utimes-dir";
  Check(FileSystem::KernelMkdir(DirPath, 0777) == OK, "create utimes directory fixture");
  Check(utimes(DirPath, times) == OK && FileSystem::KernelStat(DirPath, &stat) == OK &&
            stat.st_mtim.tv_sec == 1700000000,
        "sceKernelUtimes updates directory times");
  const std::string contained = std::string(DirPath) + "/../utimes-save.dat";
  const Kernel::KernelTimeval contained_times[2] {{1500000000, 0}, {1750000000, 0}};
  Check(utimes(contained.c_str(), contained_times) == OK &&
            FileSystem::KernelStat(Path, &stat) == OK && stat.st_atim.tv_sec == 1500000000 &&
            stat.st_mtim.tv_sec == 1750000000,
        "sceKernelUtimes resolves parent components inside the guest namespace");
  Check(utimes(DirPath, times) == OK && FileSystem::KernelStat(DirPath, &stat) == OK &&
            stat.st_atim.tv_sec == 1600000000 &&
            FileSystem::KernelStat(DirPath, &stat) == OK &&
            stat.st_atim.tv_sec == 1600000000,
        "directory stat preserves access time across calls");
  update_current(DirPath, "sceKernelUtimes without times updates directories");
  Check(FileSystem::KernelRmdir(DirPath) == OK, "remove utimes directory fixture");
  Check(FileSystem::KernelRmdir("/missing/../savedata0") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelRmdir("/savedata0") == Libs::LibKernel::KERNEL_ERROR_EBUSY &&
            FileSystem::KernelRmdir("/savedata0/") == Libs::LibKernel::KERNEL_ERROR_EBUSY &&
            FileSystem::KernelRmdir("/savedata0/.") == Libs::LibKernel::KERNEL_ERROR_EINVAL &&
            FileSystem::KernelRmdir("/savedata0/..") == Libs::LibKernel::KERNEL_ERROR_EINVAL &&
            std::filesystem::is_directory(mount_root),
        "rmdir validates canceled components before the mount-point busy check");

#ifndef _WIN32
  // Windows cannot remove an open directory; POSIX keeps the unlinked directory readable
  // through its descriptor.
  constexpr char ReplacedDirPath[] = "/savedata0/utimes-dir-replaced";
  Check(FileSystem::KernelMkdir(ReplacedDirPath, 0777) == OK,
        "create replaced directory fixture");
  const int replaced_fd = FileSystem::KernelOpen(ReplacedDirPath, 0x00020000, 0);
  const Kernel::KernelTimeval original_dir[2] {{1600000000, 0}, {1610000000, 0}};
  Check(replaced_fd >= 3 && utimes(ReplacedDirPath, original_dir) == OK &&
            FileSystem::KernelRmdir(ReplacedDirPath) == OK &&
            FileSystem::KernelMkdir(ReplacedDirPath, 0777) == OK,
        "replace an opened directory");
  const Kernel::KernelTimeval replacement_dir[2] {{1620000000, 0}, {1630000000, 0}};
  FileSystem::FileStat directory_stat {};
  Check(utimes(ReplacedDirPath, replacement_dir) == OK &&
            FileSystem::KernelFstat(replaced_fd, &directory_stat) == OK &&
            directory_stat.st_mtim.tv_sec == 1610000000,
        "fstat reads the opened directory's times, not the replacement path's");
  constexpr char ReplacedChild[] = "/savedata0/utimes-dir-replaced/child";
  const int child = FileSystem::KernelOpen(ReplacedChild, 0x602, 0777);
  std::array<char, 512> entries {};
  const int bytes = FileSystem::KernelGetdents(replaced_fd, entries.data(), entries.size());
  const std::string listing(entries.data(), static_cast<size_t>(bytes > 0 ? bytes : 0));
  Check(child >= 3 && FileSystem::KernelClose(child) == OK && bytes >= 0 &&
            listing.find("child") == std::string::npos,
        "getdents reads the opened directory's entries, not the replacement path's");
  Check(FileSystem::KernelUnlink(ReplacedChild) == OK && FileSystem::KernelClose(replaced_fd) == OK &&
            FileSystem::KernelRmdir(ReplacedDirPath) == OK,
        "remove replaced directory fixture");
#endif

  SetUnixWriteTime(FileSystem::GetRealFilename(Path), -500000000);
  Check(FileSystem::KernelStat(Path, &stat) == OK && stat.st_mtim.tv_sec == -1 &&
            stat.st_mtim.tv_nsec == 500000000,
        "negative host times normalize the nanosecond field");
  SetUnixWriteTime(FileSystem::GetRealFilename(Path), 1600000000000000000);
  Check(FileSystem::KernelStat(Path, &stat) == OK &&
            stat.st_mtim.tv_sec == 1600000000,
        "reset utimes modification time");
  update_current(Path, "sceKernelUtimes without times uses the current time");

  const Kernel::KernelTimeval invalid[2] {{1700000000, -1}, {1700000000, 0}};
  const Kernel::KernelTimeval invalid_high[2] {{1700000000, 1000000},
                                                {1700000000, 0}};
  Check(utimes(Path, invalid) == Kernel::KERNEL_ERROR_EINVAL &&
            utimes(Path, invalid_high) == Kernel::KERNEL_ERROR_EINVAL,
        "sceKernelUtimes rejects out-of-range microseconds");
  Check(utimes(nullptr, nullptr) == Kernel::KERNEL_ERROR_EFAULT &&
            utimes("", nullptr) == Kernel::KERNEL_ERROR_ENOENT &&
            utimes("/unmapped/utimes.dat", nullptr) ==
                Kernel::KERNEL_ERROR_ENOENT,
        "sceKernelUtimes reports null, empty and unmapped paths");
  const std::string separated =
      "/savedata0/" + std::string(128, 'a') + "\\" + std::string(128, 'b');
  Check(utimes(separated.c_str(), nullptr) == Kernel::KERNEL_ERROR_ENOENT,
        "backslashes separate pathname components for the limit");
  const std::string too_long = "/savedata0/" + std::string(1100, 'a');
  Check(utimes(too_long.c_str(), nullptr) == Kernel::KERNEL_ERROR_ENAMETOOLONG,
        "overlong guest pathnames are rejected");
  Check(FileSystem::KernelUnlink(Path) == OK, "remove utimes fixture");
}

void TestFsync() {
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto* symbol = symbols.Find(
      {"juWbTNM+8hw", "Posix", "libkernel", Loader::SymbolType::Func});
  Check(symbol != nullptr, "POSIX fsync export resolves");
  const auto fsync = reinterpret_cast<int (KYTY_SYSV_ABI *)(int)>(symbol->vaddr);
  const auto* data_sync = symbols.Find(
      {"30Rh4ixbKy4", "libkernel", "libkernel", Loader::SymbolType::Func});
  Check(data_sync != nullptr, "sceKernelFdatasync export resolves");
  const auto fdatasync = reinterpret_cast<int (KYTY_SYSV_ABI *)(int)>(data_sync->vaddr);
  Check(fsync(std::numeric_limits<int>::min()) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF,
        "invalid fsync descriptor reports POSIX EBADF");

  constexpr char Path[] = "/savedata0/fsync.dat";
  const int fd = FileSystem::KernelOpen(Path, 0x602, 0777);
  Check(fd >= 3 && FileSystem::KernelWrite(fd, "save", 4) == 4 &&
            fdatasync(fd) == OK && fsync(fd) == OK && FileSystem::KernelLseek(fd, 0, 1) == 4,
        "both sync calls flush a writable file without changing its offset");
  Check(FileSystem::KernelClose(fd) == OK && fsync(fd) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF,
        "closed fsync descriptor reports POSIX EBADF");
  Check(fdatasync(fd) == Libs::LibKernel::KERNEL_ERROR_EBADF,
        "closed fdatasync descriptor reports the kernel error");

  for (const auto& [path, flags] : {std::pair {"/savedata0", 0x00020000}, std::pair {Path, 0},
                                    std::pair {"/dev/urandom", 0x2}}) {
    const int descriptor = FileSystem::KernelOpen(path, flags, 0);
    Check(descriptor >= 3 && fsync(descriptor) == OK && FileSystem::KernelClose(descriptor) == OK,
          "fsync succeeds on a directory, a read-only file and a writable device");
  }
}

void TestSaveTruncate() {
  namespace Kernel = Libs::LibKernel;
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto* symbol = symbols.Find(
      {"WlyEA-sLDf0", "libkernel", "libkernel", Loader::SymbolType::Func});
  Check(symbol != nullptr, "sceKernelTruncate export resolves");
  const auto truncate =
      reinterpret_cast<int (KYTY_SYSV_ABI *)(const char*, int64_t)>(symbol->vaddr);
  constexpr char Path[] = "/savedata0/truncate-save.dat";
  constexpr char Payload[] = "profile data";
  const int fd = FileSystem::KernelOpen(Path, 0x602, 0777);
  Check(fd >= 3 && FileSystem::KernelWrite(fd, Payload, sizeof(Payload) - 1) ==
                       sizeof(Payload) - 1,
        "populate path truncation fixture");
  FileSystem::FileStat stat {};
  std::array<char, 8> bytes {};
  Check(truncate(Path, 3) == OK &&
            FileSystem::KernelFstat(fd, &stat) == OK && stat.st_size == 3 &&
            FileSystem::KernelLseek(fd, 0, 1) == sizeof(Payload) - 1 &&
            FileSystem::KernelPread(fd, bytes.data(), bytes.size(), 0) == 3 &&
            std::memcmp(bytes.data(), Payload, 3) == 0,
        "path truncate discards the tail without moving an open descriptor");
  bytes.fill('x');
  Check(truncate(Path, bytes.size()) == OK &&
            FileSystem::KernelFstat(fd, &stat) == OK && stat.st_size == bytes.size() &&
            FileSystem::KernelPread(fd, bytes.data(), bytes.size(), 0) == bytes.size() &&
            std::memcmp(bytes.data(), Payload, 3) == 0 &&
            std::all_of(bytes.begin() + 3, bytes.end(), [](char byte) { return byte == 0; }) &&
            FileSystem::KernelLseek(fd, 0, 1) == sizeof(Payload) - 1,
        "path truncate extends with zero bytes and preserves the descriptor position");
  Check(truncate(Path, -1) == Kernel::KERNEL_ERROR_EINVAL &&
            truncate(nullptr, 0) == Kernel::KERNEL_ERROR_EFAULT &&
            truncate("truncate-save.dat", 0) == Kernel::KERNEL_ERROR_EINVAL &&
            truncate("/savedata0/missing-save.dat", 0) == Kernel::KERNEL_ERROR_ENOENT &&
            truncate("/savedata0", 0) == Kernel::KERNEL_ERROR_EISDIR &&
            truncate("/savedata0/truncate-save.dat/child", 0) == Kernel::KERNEL_ERROR_ENOTDIR &&
            FileSystem::KernelFstat(fd, &stat) == OK && stat.st_size == bytes.size() &&
            FileSystem::KernelLseek(fd, 0, 1) == sizeof(Payload) - 1,
        "path truncate errors preserve file size and descriptor position");
  Check(truncate("/dev/urandom", 0) == OK,
        "path truncate is a no-op for a nonregular nondirectory file");
  std::string long_path = "/savedata0";
  long_path.resize(1024, '/');
  Check(truncate(long_path.c_str(), 0) == Kernel::KERNEL_ERROR_ENAMETOOLONG,
        "path truncate rejects a pathname beyond the guest length limit");
  long_path.pop_back();
  Check(truncate(long_path.c_str(), 0) == Kernel::KERNEL_ERROR_EISDIR &&
            truncate((std::string("/savedata0/") + std::string(256, 'a')).c_str(), 0) ==
                Kernel::KERNEL_ERROR_ENAMETOOLONG,
        "path truncate permits the pathname length limit and bounds each component");
  Check(FileSystem::KernelClose(fd) == OK, "close path truncation fixture");
}

void TestSaveWritev() {
  namespace Kernel = Libs::LibKernel;
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto resolve = [&](const char* nid) {
    const auto* symbol = symbols.Find(
        {nid, "libkernel", "libkernel", Loader::SymbolType::Func});
    Check(symbol != nullptr, "vectored write export resolves");
    return symbol->vaddr;
  };
  const auto writev = reinterpret_cast<int64_t (KYTY_SYSV_ABI *)(
      int, const FileSystem::KernelIovec*, int)>(resolve("kAt6VDbHmro"));
  const auto pwritev = reinterpret_cast<int64_t (KYTY_SYSV_ABI *)(
      int, const FileSystem::KernelIovec*, int, int64_t)>(resolve("mBd4AfLP+u8"));
  constexpr char Path[] = "/savedata0/vector-save.dat";
  char first[] = "abc";
  char second[] = "DE";
  const std::array<FileSystem::KernelIovec, 3> buffers {{
      {first, 3}, {nullptr, 0}, {second, 2}}};
  const int fd = FileSystem::KernelOpen(Path, 0x602, 0777);
  Check(fd >= 3 && FileSystem::KernelWrite(fd, "_", 1) == 1 &&
            writev(fd, buffers.data(), buffers.size()) == 5 &&
            FileSystem::KernelLseek(fd, 0, 1) == 6,
        "writev writes consecutive segments and advances the descriptor position");
  std::array<char, 6> bytes {};
  Check(FileSystem::KernelPread(fd, bytes.data(), bytes.size(), 0) == bytes.size() &&
            std::memcmp(bytes.data(), "_abcDE", bytes.size()) == 0,
        "writev preserves the prefix and writes every nonempty segment in order");
  char replacement[] = "12";
  const std::array<FileSystem::KernelIovec, 2> patch {{
      {replacement, 1}, {replacement + 1, 1}}};
  Check(pwritev(fd, patch.data(), patch.size(), 1) == 2 &&
            FileSystem::KernelLseek(fd, 0, 1) == 6 &&
            FileSystem::KernelPread(fd, bytes.data(), bytes.size(), 0) == bytes.size() &&
            std::memcmp(bytes.data(), "_12cDE", bytes.size()) == 0,
        "pwritev shares segment ordering while preserving the descriptor position");

  const std::array<FileSystem::KernelIovec, 2> invalid {{
      {first, 1}, {nullptr, 1}}};
  const std::array<FileSystem::KernelIovec, 2> oversized {{
      {first, 1}, {second, static_cast<size_t>(std::numeric_limits<int>::max())}}};
  Check(writev(fd, nullptr, 1) == Kernel::KERNEL_ERROR_EFAULT &&
            writev(fd, invalid.data(), invalid.size()) == Kernel::KERNEL_ERROR_EFAULT &&
            writev(fd, buffers.data(), -1) == Kernel::KERNEL_ERROR_EINVAL &&
            writev(fd, buffers.data(), 1025) == Kernel::KERNEL_ERROR_EINVAL &&
            writev(fd, oversized.data(), oversized.size()) == Kernel::KERNEL_ERROR_EINVAL &&
            pwritev(fd, patch.data(), patch.size(), -1) == Kernel::KERNEL_ERROR_EINVAL &&
            writev(-1, buffers.data(), buffers.size()) == Kernel::KERNEL_ERROR_EBADF &&
            writev(fd, nullptr, 0) == 0 &&
            FileSystem::KernelLseek(fd, 0, 1) == 6 &&
            FileSystem::KernelPread(fd, bytes.data(), bytes.size(), 0) == bytes.size() &&
            std::memcmp(bytes.data(), "_12cDE", bytes.size()) == 0,
        "invalid vectors fail before writing any segment or moving the descriptor");
  const int reader = FileSystem::KernelOpen(Path, 0, 0);
  Check(reader >= 3 && writev(reader, buffers.data(), buffers.size()) ==
                           Kernel::KERNEL_ERROR_EBADF &&
            FileSystem::KernelLseek(reader, 0, 1) == 0 &&
            FileSystem::KernelClose(reader) == OK,
        "writev rejects a read-only descriptor without moving it");

  const int append = FileSystem::KernelOpen(Path, 0xa, 0);
  Check(append >= 3 && FileSystem::KernelLseek(append, 1, 0) == 1 &&
            writev(append, buffers.data(), buffers.size()) == 5 &&
            FileSystem::KernelLseek(append, 0, 1) == 11 &&
            FileSystem::KernelLseek(append, 1, 0) == 1 &&
            pwritev(append, patch.data(), patch.size(), 0) == 2 &&
            FileSystem::KernelLseek(append, 0, 1) == 1,
        "append vectored writes target EOF while positional writes preserve the cursor");
  std::array<char, 13> appended {};
  Check(FileSystem::KernelPread(fd, appended.data(), appended.size(), 0) == appended.size() &&
            std::memcmp(appended.data(), "_12cDEabcDE12", appended.size()) == 0,
        "append writes retain the original contents and ordered segments");
  Check(FileSystem::KernelClose(append) == OK && FileSystem::KernelClose(fd) == OK,
        "close vectored write fixtures");
}

void TestAioBatches() {
  namespace Kernel = Libs::LibKernel;
  Loader::SymbolDatabase symbols;
  Libs::InitLibKernel_1(&symbols);
  const auto find = [&](const char *nid) {
    const auto *symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "AIO exports resolve");
    return symbol->vaddr;
  };
  struct Result { int64_t return_value; uint32_t state; };
  struct Request {
    int64_t offset;
    size_t size;
    void *buffer;
    Result *result;
    int32_t fd;
  };
  using Submit = int (KYTY_SYSV_ABI *)(Request *, int32_t, int32_t, int32_t *);
  using Batch = int (KYTY_SYSV_ABI *)(int32_t *, int32_t, int32_t *);
  using Single = int (KYTY_SYSV_ABI *)(int32_t, int32_t *);
  using Wait = int (KYTY_SYSV_ABI *)(int32_t, int32_t *, uint32_t *);
  using WaitBatch = int (KYTY_SYSV_ABI *)(int32_t *, int32_t, int32_t *, uint32_t, uint32_t *);
  const auto submit = reinterpret_cast<Submit>(find("HgX7+AORI58"));
  const auto poll = reinterpret_cast<Batch>(find("o7O4z3jwKzo"));
  const auto erase = reinterpret_cast<Batch>(find("Ft3EtsZzAoY"));
  const auto poll_one = reinterpret_cast<Single>(find("2pOuoWoCxdk"));
  const auto erase_one = reinterpret_cast<Single>(find("5TgME6AYty4"));
  const auto wait = reinterpret_cast<Wait>(find("KOF-oJbQVvc"));
  const auto wait_batch = reinterpret_cast<WaitBatch>(find("lgK+oIWkJyA"));
  constexpr char Payload[] = "AIO payload";
  const int fd = FileSystem::KernelOpen("/savedata0/aio.dat", 0x602, 0777);
  Check(fd >= 3 && FileSystem::KernelWrite(fd, Payload, sizeof(Payload)) == sizeof(Payload),
        "create AIO read fixture");
  std::array<int32_t, 3> ids {};
  std::array<char, 4> buffer {};
  Result result {};
  Request request {2, buffer.size(), buffer.data(), &result, fd};
  for (int i = 0; i < 2; ++i) {
    Check(submit(&request, 1, 2, &ids[i]) == OK &&
              result.return_value == buffer.size() && result.state == 3 &&
              std::memcmp(buffer.data(), Payload + 2, buffer.size()) == 0,
          "AIO submission reads bytes at the requested offset");
  }
  ids[2] = -1;
  std::array<int32_t, 3> states {-1, -1, -1};
  uint32_t timeout = 0;
  Check(wait_batch(ids.data(), ids.size(), states.data(), 2, &timeout) == OK &&
            states[0] == 3 && states[1] == 3 && states[2] == Kernel::KERNEL_ERROR_ESRCH,
        "OR wait observes completed reads and invalid-ID errors even with a zero timeout");
  Check(poll_one(ids[0], &states[0]) == OK && states[0] == (3 | 0x10000) &&
            poll(ids.data(), 2, states.data()) == OK &&
            states[0] == (3 | 0x10000) && states[1] == (3 | 0x10000) &&
            wait(ids[0], &states[0], nullptr) == OK && states[0] == (3 | 0x10000),
        "single and batch polls and waits share completion notification state");
  timeout = 1000000;
  Check(wait_batch(ids.data(), ids.size(), states.data(), 1, &timeout) == OK &&
            states[0] == (3 | 0x10000) && states[1] == (3 | 0x10000) &&
            states[2] == Kernel::KERNEL_ERROR_ESRCH && timeout <= 1000000 &&
            wait_batch(ids.data(), ids.size(), states.data(), 2, nullptr) == OK &&
            wait_batch(ids.data(), 1, states.data(), 0, nullptr) == OK,
        "AND and OR waits return when all IDs are terminal and one-ID waits ignore mode");
  Check(erase(ids.data(), ids.size(), states.data()) == OK &&
            states[0] == OK && states[1] == OK && states[2] == Kernel::KERNEL_ERROR_ESRCH,
        "batch deletion writes per-request results");
  Check(poll_one(ids[0], &states[0]) == OK && states[0] == Kernel::KERNEL_ERROR_ESRCH &&
            erase_one(ids[1], &states[1]) == OK && states[1] == Kernel::KERNEL_ERROR_ESRCH,
        "deleted AIO IDs are invalid for single-request APIs");
  for (const auto batch : {poll, erase}) {
    states.fill(42);
    Check(batch(nullptr, 1, states.data()) == Kernel::KERNEL_ERROR_EFAULT &&
              batch(ids.data(), 1, nullptr) == Kernel::KERNEL_ERROR_EFAULT &&
              batch(ids.data(), 0, states.data()) == Kernel::KERNEL_ERROR_EINVAL &&
              batch(ids.data(), 129, states.data()) == Kernel::KERNEL_ERROR_EINVAL &&
              states == std::array<int32_t, 3> {42, 42, 42},
          "invalid batch arguments do not modify outputs");
    std::array<int32_t, 128> invalid_ids {};
    std::array<int32_t, 128> errors {};
    Check(batch(invalid_ids.data(), invalid_ids.size(), errors.data()) == OK &&
              std::all_of(errors.begin(), errors.end(), [](int32_t error) {
                return error == Kernel::KERNEL_ERROR_ESRCH;
              }),
          "maximum-sized batch returns all invalid-ID errors");
  }
  states.fill(42);
  Check(wait_batch(nullptr, 1, states.data(), 1, nullptr) == Kernel::KERNEL_ERROR_EFAULT &&
            wait_batch(ids.data(), 1, nullptr, 1, nullptr) == Kernel::KERNEL_ERROR_EFAULT &&
            wait_batch(ids.data(), 0, states.data(), 1, nullptr) == Kernel::KERNEL_ERROR_EINVAL &&
            wait_batch(ids.data(), 129, states.data(), 1, nullptr) == Kernel::KERNEL_ERROR_EINVAL &&
            wait_batch(ids.data(), 2, states.data(), 0, nullptr) == Kernel::KERNEL_ERROR_EINVAL &&
            wait_batch(ids.data(), 2, states.data(), 3, nullptr) == Kernel::KERNEL_ERROR_EINVAL &&
            states == std::array<int32_t, 3> {42, 42, 42},
        "invalid wait arguments do not modify outputs");
  std::array<int32_t, 128> invalid_ids {};
  std::array<int32_t, 128> errors {};
  Check(wait_batch(invalid_ids.data(), invalid_ids.size(), errors.data(), 1, nullptr) == OK &&
            std::all_of(errors.begin(), errors.end(), [](int32_t error) {
              return error == Kernel::KERNEL_ERROR_ESRCH;
            }),
        "maximum-sized wait returns every invalid-ID error");
  Check(FileSystem::KernelClose(fd) == OK, "close AIO read fixture");
}

void TestNpCommerceDialog() {
  Loader::SymbolDatabase symbols;
  Libs::LibNpCommerce::InitNet_1_NpCommerce(&symbols);
  const auto find = [&](const char *nid) {
    const auto *symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "NpCommerce dialog exports resolve");
    return symbol->vaddr;
  };
  using Call = int (KYTY_SYSV_ABI *)();
  using Open = int (KYTY_SYSV_ABI *)(const void *);
  using GetResult = int (KYTY_SYSV_ABI *)(void *);
  const auto initialize = reinterpret_cast<Call>(find("0aR2aWmQal4"));
  const auto terminate = reinterpret_cast<Call>(find("m-I92Ab50W8"));
  const auto update = reinterpret_cast<Call>(find("LR5cwFMMCVE"));
  const auto open = reinterpret_cast<Open>(find("DfSCDRA3EjY"));
  const auto get_result = reinterpret_cast<GetResult>(find("r42bWcQbtZY"));
  struct BaseParam {
    uint64_t size;
    uint8_t reserved[36];
    uint32_t magic;
  };
  struct Param {
    BaseParam base;
    int32_t size, user_id, mode;
    uint32_t service_label;
    const char *const *targets;
    uint32_t num_targets, padding;
    uint64_t features;
    void *user_data;
    uint8_t reserved[32];
  } param {};
  struct Result {
    int32_t result;
    bool authorized;
    void *user_data;
    uint8_t reserved[32];
  } result {};
  static_assert(sizeof(Param) == 128 && offsetof(Param, user_data) == 88);
  static_assert(sizeof(Result) == 48 && offsetof(Result, user_data) == 8);
  param.base.size = sizeof(BaseParam);
  param.base.magic = static_cast<uint32_t>(0xC0D1A109u + reinterpret_cast<uintptr_t>(&param.base));
  param.size = sizeof(param);
  param.user_id = 1;
  param.user_data = &symbols;
  Check(open(&param) == static_cast<int>(0x80B80003u) &&
            get_result(&result) == static_cast<int>(0x80B80003u),
        "NpCommerce dialog calls require initialization");
  Check(initialize() == OK && update() == 1 &&
            get_result(&result) == static_cast<int>(0x80B80005u),
        "NpCommerce dialog result requires completion");
  Check(open(nullptr) == static_cast<int>(0x80B8000Du) && update() == 1 &&
            get_result(nullptr) == static_cast<int>(0x80B8000Du),
        "NpCommerce dialog rejects null arguments");
  Check(open(&param) == OK && update() == 3, "NpCommerce dialog finishes without a store");
  param.user_data = nullptr;
  result.authorized = true;
  Check(get_result(&result) == 1 && result.result == 1 && !result.authorized &&
            result.user_data == &symbols,
        "NpCommerce cancellation returns the original user data");
  param.mode = 5;
  Check(open(&param) == OK && get_result(&result) == 1 && !result.authorized &&
            result.user_data == nullptr,
        "NpCommerce dialog can reopen with fresh result data");
  const auto invalid_param = [&] {
    Check(open(&param) == static_cast<int>(0x80B8000Au) && update() == 3 &&
              get_result(&result) == static_cast<int>(0x80B8000Au) &&
              result.result == static_cast<int>(0x80B8000Au) && !result.authorized,
          "NpCommerce dialog reports invalid parameters in the completion result");
  };
  param.mode = 99;
  invalid_param();
  param.mode = -1;
  invalid_param();
  param.mode = 0;
  param.size = 64;
  invalid_param();
  param.size = sizeof(param);
  param.reserved[0] = 1;
  invalid_param();
  param.reserved[0] = 0;
  Check(open(&param) == OK && get_result(&result) == 1 && terminate() == OK && update() == 0 &&
            get_result(&result) == static_cast<int>(0x80B80003u),
        "NpCommerce dialog recovers from invalid parameters and terminates");
}

void TestNpWebApi2Memory() {
  Loader::SymbolDatabase symbols;
  Libs::LibNpWebApi2::InitNet_1_NpWebApi2(&symbols);
  const auto find = [&](const char *nid) {
    const auto *symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "NpWebApi2 library and memory exports resolve");
    return symbol->vaddr;
  };
  struct Stats { size_t pool, maximum, current; int32_t reserved; };
  static_assert(sizeof(Stats) == 32 && offsetof(Stats, reserved) == 24);
  using Initialize = int (KYTY_SYSV_ABI *)(int, size_t);
  using GetStats = int (KYTY_SYSV_ABI *)(int, Stats *);
  using Terminate = int (KYTY_SYSV_ABI *)(int);
  const auto initialize = reinterpret_cast<Initialize>(find("+o9816YQhqQ"));
  const auto get_stats = reinterpret_cast<GetStats>(find("Xweb+naPZ8Y"));
  const auto terminate = reinterpret_cast<Terminate>(find("bEvXpcEk200"));
  const int first = initialize(1, 65537);
  const int second = initialize(1, 16384);
  Stats stats {1, 2, 3, 4};
  Check(first > 0 && second > 0 && first != second &&
            get_stats(first, &stats) == OK && stats.pool == 81920 &&
            stats.maximum == 0 && stats.current == 0 && stats.reserved == 0 &&
            get_stats(second, &stats) == OK && stats.pool == 16384,
        "NpWebApi2 statistics retain each context's rounded pool capacity");
  Check(get_stats(first, nullptr) == static_cast<int32_t>(0x80553402) &&
            get_stats(0, &stats) == static_cast<int32_t>(0x80553403) &&
            initialize(1, std::numeric_limits<size_t>::max()) == static_cast<int32_t>(0x80553402),
        "NpWebApi2 statistics validate output, context ID, and pool rounding");
  Check(terminate(first) == OK &&
            get_stats(first, &stats) == static_cast<int32_t>(0x80553404) &&
            terminate(first) == static_cast<int32_t>(0x80553404) &&
            terminate(-1) == static_cast<int32_t>(0x80553403) &&
            get_stats(second, &stats) == OK && stats.pool == 16384 &&
            terminate(second) == OK,
        "NpWebApi2 termination removes only the selected library context");
}

void CheckMountRoot(const std::filesystem::path &root) {
  Common::File cache;
  Check(cache.Create(root / "rpf.cache"), "create directory listing fixture");
  cache.Close();
  FileSystem::Mount(root, "/app0");
  Check(FileSystem::GetRealFilename("/app0/rpf.cache") == root / "rpf.cache",
        "resolve mount descendant");
  Check(FileSystem::GetRealFilename("/app01/rpf.cache").empty(),
        "mount prefix must end at a path component");
  std::filesystem::create_directories(root / "nested");
  Check(FileSystem::GetRealFilename("/app0/nested/../rpf.cache") == root / "rpf.cache" &&
            FileSystem::GetRealFilename("/app0/missing/../rpf.cache").empty() &&
            FileSystem::GetRealFilename("/app0/rpf.cache/../rpf.cache").empty() &&
            FileSystem::KernelOpen("/app0/missing/../rpf.cache", 0, 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelRmdir("/app0/missing/../nested") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::exists(root / "nested"),
        "parent traversal requires the cancelled component to exist inside the mount");
  FileSystem::FileStat stat {};
  const int dot_dir = FileSystem::KernelOpen("/app0/nested/.", 0x00020000, 0);
  Check(dot_dir >= 3 && FileSystem::KernelClose(dot_dir) == OK &&
            FileSystem::KernelOpen("/app0/rpf.cache/.", 0x401, 0777) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat("/app0/rpf.cache/.", &stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::GetRealFilename("/app0/rpf.cache/.").empty() &&
            FileSystem::GetRealFilename("/app0/nested/.") == root / "nested" &&
            FileSystem::GetRealFilename("/missing/../app0/rpf.cache").empty() &&
            FileSystem::GetRealFilename("/app0/missing/../app0/rpf.cache").empty() &&
            FileSystem::GetRealFilename("/app0/../app0/rpf.cache") == root / "rpf.cache",
        "terminal dot requires a directory and unmapped canceled components fail");
  Check(FileSystem::KernelMkdir("/app0/trailing-new/", 0777) == OK &&
            std::filesystem::is_directory(root / "trailing-new") &&
            FileSystem::KernelRmdir("/app0/trailing-new/") == OK,
        "mkdir accepts a missing directory with a trailing separator");
  Check(FileSystem::KernelMkdir("/app0/trailing-dot/.", 0777) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(root / "trailing-dot"),
        "mkdir rejects a terminal dot on a missing directory");

#ifndef _WIN32
  const auto alias_mount_a = root / "alias-mount-a";
  const auto alias_mount_b = root / "alias-mount-b";
  std::filesystem::create_directories(alias_mount_a / "sub" / "dir");
  std::filesystem::create_directories(alias_mount_a / "b");
  std::filesystem::create_directories(alias_mount_b);
  Common::File mount_a_file;
  Common::File mount_b_file;
  Check(mount_a_file.Create(alias_mount_a / "b" / "file") &&
            mount_b_file.Create(alias_mount_b / "file"),
        "create symlink mount selection fixtures");
  mount_a_file.Close();
  mount_b_file.Close();
  uint32_t written = 0;
  Check(mount_a_file.Open(alias_mount_a / "b" / "file", Common::File::Mode::Write) &&
            mount_b_file.Open(alias_mount_b / "file", Common::File::Mode::Write),
        "populate symlink mount selection fixtures");
  mount_a_file.Write("a", 1, &written);
  mount_b_file.Write("b", 1, &written);
  mount_a_file.Close();
  mount_b_file.Close();
  std::error_code alias_link_error;
  std::filesystem::create_directory_symlink(alias_mount_a / "sub" / "dir",
                                            alias_mount_a / "link", alias_link_error);
  Check(!alias_link_error, "create symlink mount selection link");
  if (!alias_link_error) {
    FileSystem::Mount(alias_mount_a, "/a");
    FileSystem::Mount(alias_mount_b, "/b");
    const int alias_fd = FileSystem::KernelOpen("/a/link/../../b/file", 0x401, 0777);
    Check(alias_fd >= 3 && FileSystem::KernelClose(alias_fd) == OK &&
              Common::File::Size(alias_mount_a / "b" / "file") == 0 &&
              Common::File::Size(alias_mount_b / "file") == 1,
          "symlink parent traversal stays within the resolved mount");
    FileSystem::Umount("/b");
    FileSystem::Umount("/a");
  }
  const auto backing_target = root / "backing-mount-target";
  std::filesystem::create_directories(backing_target / "child");
  const auto backing_link = root / "backing-mount-link";
  std::filesystem::create_directory_symlink(backing_target, backing_link, alias_link_error);
  if (!alias_link_error) {
    const auto nested_alias_a = root / "nested-alias-a";
    const auto nested_alias_b = root / "nested-alias-b";
    std::filesystem::create_directories(nested_alias_a / "sub" / "nested");
    std::filesystem::create_directories(nested_alias_b);
    Common::File nested_a_file;
    Check(nested_a_file.Create(nested_alias_a / "sub" / "nested" / "file"),
          "create nested alias mount fixture");
    nested_a_file.Close();
    std::filesystem::create_directory_symlink("sub", nested_alias_a / "parent", alias_link_error);
    std::filesystem::create_directory_symlink("sub/nested", nested_alias_a / "direct",
                                              alias_link_error);
    FileSystem::Mount(nested_alias_a, "/outer");
    FileSystem::Mount(nested_alias_b, "/outer/sub/nested");
    Check(FileSystem::GetRealFilename("/outer/parent/nested/file") ==
                nested_alias_a / "sub" / "nested" / "file" &&
              FileSystem::GetRealFilename("/outer/direct/file") ==
                  nested_alias_a / "sub" / "nested" / "file",
          "symlinks into nested mount paths stay in the source mount consistently");
    FileSystem::Umount("/outer/sub/nested");
    FileSystem::Umount("/outer");

    const auto case_mount_a = root / "case-mount-a";
    const auto case_mount_b = root / "case-mount-b";
    std::filesystem::create_directories(case_mount_a / "sub" / "nested");
    std::filesystem::create_directories(case_mount_b);
    Common::File case_a_file;
    Check(case_a_file.Create(case_mount_a / "sub" / "nested" / "file"),
          "create case-variant mount fixture");
    case_a_file.Close();
    FileSystem::Mount(case_mount_a, "/caseouter");
    FileSystem::Mount(case_mount_b, "/caseouter/sub/nested");
    {
      const auto case_real_name =
          FileSystem::GetRealFilename("/caseouter/Sub/nested/file");
      std::error_code case_equivalent_error;
      Check(!case_real_name.empty() &&
                std::filesystem::equivalent(
                    case_real_name, case_mount_a / "sub" / "nested" / "file",
                    case_equivalent_error) &&
                !case_equivalent_error,
            "case-variant guest components keep the guest mount spelling");
    }
    FileSystem::Umount("/caseouter/sub/nested");
    FileSystem::Umount("/caseouter");

    FileSystem::Mount(backing_link / "", "/backing");
    Check(FileSystem::KernelUnlink("/backing") == Libs::LibKernel::KERNEL_ERROR_EPERM &&
              FileSystem::KernelUnlink("/backing/child/..") ==
                  Libs::LibKernel::KERNEL_ERROR_EPERM &&
              FileSystem::KernelUnlink("/backing/.") == Libs::LibKernel::KERNEL_ERROR_EPERM &&
              FileSystem::KernelRename("/backing", "/app0/backing-moved") ==
                  Libs::LibKernel::KERNEL_ERROR_EBUSY &&
              FileSystem::KernelRename("/app0/rpf.cache", "/backing") ==
                  Libs::LibKernel::KERNEL_ERROR_EBUSY &&
              FileSystem::KernelRename("/backing/child/..", "/app0/backing-moved") ==
                  Libs::LibKernel::KERNEL_ERROR_EBUSY &&
              std::filesystem::is_symlink(backing_link) &&
              std::filesystem::exists(root / "rpf.cache"),
          "unlink and rename refuse the mount's backing directory symlink");
    FileSystem::Umount("/backing");
  }
#endif

  const auto root_mount_host = root / "root-mount-host";
  std::filesystem::create_directories(root_mount_host / "dir");
  Common::File root_mount_file;
  Check(root_mount_file.Create(root_mount_host / "dir" / "file"),
        "create root mount fixture");
  root_mount_file.Close();
  SetUnixWriteTime(root_mount_host, 1700000000123456700);
  FileSystem::Mount(root_mount_host, "/");
  const int root_fd = FileSystem::KernelOpen("/", 0x00020000, 0);
  const int root_dot_fd = FileSystem::KernelOpen("/.", 0x00020000, 0);
  FileSystem::FileStat root_stat {};
  Check(FileSystem::GetRealFilename("/") == root_mount_host &&
            FileSystem::GetRealFilename("/dir/file") == root_mount_host / "dir" / "file" &&
            FileSystem::GetRealFilename("/app0/rpf.cache") == root / "rpf.cache" &&
            root_fd >= 3 && FileSystem::KernelClose(root_fd) == OK && root_dot_fd >= 3 &&
            FileSystem::KernelClose(root_dot_fd) == OK &&
            FileSystem::KernelStat("/", &root_stat) == OK &&
            root_stat.st_mtim.tv_sec == 1700000000 && root_stat.st_mtim.tv_nsec == 123456700,
        "root mount serves descendants, the bare root, and root metadata");
  FileSystem::Umount("/");
  FileSystem::FileStat fallback_stat {};
  Check(FileSystem::KernelStat("/", &fallback_stat) == OK &&
            fallback_stat.st_mtim.tv_sec == 0,
        "unmounted guest root keeps synthetic metadata");

  const auto outer_host = root / "nested-mount-outer";
  const auto nested_host = root / "nested-mount-inner";
  std::filesystem::create_directories(outer_host);
  std::filesystem::create_directories(nested_host);
  Common::File outer_file;
  Check(outer_file.Create(outer_host / "file"), "create nested mount outer file");
  outer_file.Close();
  FileSystem::Mount(outer_host, "/outer");
  FileSystem::Mount(nested_host, "/outer/nested");
  Check(FileSystem::GetRealFilename("/outer/nested/../file") == outer_host / "file" &&
            FileSystem::GetRealFilename("/outer/nested/./../file") == outer_host / "file",
        "canceled nested mount root does not require an outer host directory");
  FileSystem::Umount("/outer/nested");
  FileSystem::Umount("/outer");

  for (const char *path : {"/app0", "/app0/"}) {
    for (const int flags : {0, 0x00020000}) {
      const int fd = FileSystem::KernelOpen(path, flags, 0);
      Check(fd >= 3, "open mounted root with O_RDONLY or O_DIRECTORY");
      std::array<char, 512> entries {};
      const int size = FileSystem::KernelGetdents(fd, entries.data(), entries.size());
      Check(size > 0 && size <= entries.size(), "enumerate mounted root");
      bool found = false;
      for (int offset = 0; offset < size;) {
        // Directory record: inode, record length, type, name length, name.
        Check(size - offset >= 8, "directory record header fits");
        uint16_t length = 0;
        std::memcpy(&length, entries.data() + offset + 4, sizeof(length));
        const auto name_length = static_cast<uint8_t>(entries[offset + 7]);
        Check(length >= 8 + name_length + 1 && length <= size - offset,
              "directory record and name fit");
        if (std::string_view(entries.data() + offset + 8, name_length) == "rpf.cache") {
          Check(entries[offset + 6] == 8, "cache directory entry is a regular file");
          found = true;
        }
        offset += length;
      }
      Check(found, "mounted root listing contains rpf.cache");
      Check(FileSystem::KernelClose(fd) == OK, "close mounted root");
    }
  }
  FileSystem::Umount("/app0");
  Check(FileSystem::GetRealFilename("/app0/rpf.cache").empty(),
        "unmount by guest path");
  for (const auto &folder : {root, root / ""}) {
    for (const auto &host : {root, root / ""}) {
      FileSystem::Mount(folder, "/app0");
      FileSystem::Umount(Common::PathToGenericString(host));
      Check(FileSystem::GetRealFilename("/app0/rpf.cache").empty(),
            "unmount by host path with or without trailing separator");
    }
  }
}

void CheckUnmappedPaths(const std::filesystem::path &root) {
  const auto host_file = root / "host-only.dat";
  const auto host_path = Common::PathToGenericString(host_file);
  Common::File fixture;
  Check(fixture.Create(host_file), "create unmapped host file");
  fixture.Close();

  FileSystem::FileStat stat {};
  Check(FileSystem::KernelStat("/", &stat) == OK && (stat.st_mode & 0170000u) == 0040000u,
        "the guest root is a directory without a mount");
  Check(FileSystem::GetRealFilename(host_path).empty() &&
            FileSystem::KernelOpen(host_path.c_str(), 0, 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat(host_path.c_str(), &stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelCheckReachability(host_path.c_str()) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "existing host files are absent from the guest namespace");
  Check(FileSystem::KernelUnlink(host_path.c_str()) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelRmdir(Common::PathToGenericString(root).c_str()) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::exists(host_file),
        "unmapped host files and directories cannot be removed");

  const auto missing = Common::PathToGenericString(root / "unmapped-create");
  Check(FileSystem::KernelOpen(missing.c_str(), 0x601, 0777) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelMkdir(missing.c_str(), 0777) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            !std::filesystem::exists(root / "unmapped-create"),
        "creation requires a mounted guest destination");

  FileSystem::Mount(root, "/app0");
  Check(FileSystem::KernelRename("/app0/host-only.dat", missing.c_str()) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::exists(host_file) &&
            !std::filesystem::exists(root / "unmapped-create"),
        "rename to an unmapped destination preserves the source");
  FileSystem::Umount("/app0");
}

static bool CreateRenameRecoveryFixture(const std::filesystem::path &directory,
                                        const std::string &destination_name,
                                        const std::string &state = "staged") {
  std::filesystem::create_directories(directory);
  const auto backup = directory / ".kyty-rename-0";
  const auto source = directory / "source";
  const auto meta = directory / ".kyty-rename-0.meta";
  Common::File backup_file;
  Common::File source_file;
  Common::File meta_file;
  if (!backup_file.Create(backup) || !source_file.Create(source) || !meta_file.Create(meta)) {
    return false;
  }
  uint32_t written = 0;
  backup_file.Write("o", 1, &written);
  backup_file.Close();
  source_file.Close();
  sys_file_identity_t identity {};
  const bool known = SysFileGetEntryIdentity(source, identity);
  sys_file_identity_t backup_identity {};
  const bool backup_known = SysFileGetEntryIdentity(backup, backup_identity);
  const std::string source_string = Common::PathToString(source);
  const std::string meta_contents =
      "kyty-rename-v2\nstate=" + state + "\nsource_identity=" +
      std::string(known ? "1" : "0") + "\nsource_device=" +
      std::to_string(identity.device) + "\nsource_inode=" +
      std::to_string(identity.inode) + "\nbackup_identity=" +
      std::string(backup_known ? "1" : "0") + "\nbackup_device=" +
      std::to_string(backup_identity.device) + "\nbackup_inode=" +
      std::to_string(backup_identity.inode) + "\ndestination_length=" +
      std::to_string(destination_name.size()) + "\nsource_length=" +
      std::to_string(source_string.size()) + "\n" + destination_name + source_string;
  meta_file.Write(meta_contents.data(), static_cast<uint32_t>(meta_contents.size()), &written);
  meta_file.Close();
  return true;
}

// A folder mounted read-only at /app0 rejects mutations; /hostapp of the same folder stays writable.
void CheckReadOnlyAppFolder(const std::filesystem::path &root) {
  constexpr int ReadOnly = Libs::LibKernel::KERNEL_ERROR_EROFS;
  const auto folder = root / "app0-folder";
  std::filesystem::create_directories(folder / "dir");
  Common::File fixture;
  Check(fixture.Create(folder / "data.bin"), "create /app0 folder fixture");
  fixture.Close();
  FileSystem::Mount(folder, "/app0", true);
  FileSystem::Mount(folder, "/hostapp");

  {
    FileSystem::FileStat ro_stat {};
    Check(FileSystem::KernelStat("/app0/data.bin", &ro_stat) == OK &&
              FileSystem::KernelStat("/app0/dir", &ro_stat) == OK &&
              FileSystem::KernelStat("/app0/dir/", &ro_stat) == OK &&
              FileSystem::KernelStat("/app0/dir/.", &ro_stat) == OK &&
              FileSystem::KernelStat("/app0/data.bin/", &ro_stat) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              FileSystem::KernelStat("/app0/data.bin/.", &ro_stat) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              FileSystem::KernelStat("/app0/missing.bin/", &ro_stat) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT,
          "read-only mount stat enforces directory qualification for trailing separators");
  }

  for (const int flags : {1, 2, 0x0400}) {
    Check(FileSystem::KernelOpen("/app0/data.bin", flags, 0777) == ReadOnly &&
              FileSystem::KernelOpen("/app0/new.bin", flags, 0777) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT,
          "/app0 rejects write and truncate opens after the existence check");
  }
  Check(FileSystem::KernelOpen("/app0/new.bin", 0x0200, 0777) == ReadOnly &&
            FileSystem::KernelOpen("/app0/data.bin", 0x0601, 0777) == ReadOnly &&
            FileSystem::KernelOpen("/app0/data.bin", 0x0a01, 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EEXIST &&
            FileSystem::KernelOpen("/app0/dir", 0x0a00, 0777) == Libs::LibKernel::KERNEL_ERROR_EEXIST,
        "/app0 rejects creating files after the exclusive check");
  Check(FileSystem::KernelTruncate("/app0/data.bin", 0) == ReadOnly &&
            FileSystem::KernelTruncate("/app0/new.bin", 0) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelTruncate("/app0/dir", 0) == Libs::LibKernel::KERNEL_ERROR_EISDIR &&
            FileSystem::KernelUtimes("/app0/data.bin", nullptr) == ReadOnly &&
            FileSystem::KernelUtimes("/app0/missing-utimes", nullptr) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelUnlink("/app0/data.bin") == ReadOnly &&
            FileSystem::KernelMkdir("/app0/dir", 0777) == Libs::LibKernel::KERNEL_ERROR_EEXIST &&
            FileSystem::KernelMkdir("/app0/new-dir", 0777) == ReadOnly &&
            FileSystem::KernelRmdir("/app0/dir") == ReadOnly &&
            FileSystem::KernelRename("/app0/data.bin", "/hostapp/renamed.bin") == ReadOnly &&
            FileSystem::KernelRename("/hostapp/data.bin", "/app0/renamed.bin") == ReadOnly,
        "/app0 rejects path mutations");
  Check(std::filesystem::exists(folder / "data.bin") && std::filesystem::exists(folder / "dir") &&
            !std::filesystem::exists(folder / "new.bin") &&
            !std::filesystem::exists(folder / "new-dir") &&
            !std::filesystem::exists(folder / "renamed.bin"),
        "/app0 mutations leave the host folder unchanged");

  const int read = FileSystem::KernelOpen("/app0/data.bin", 0, 0);
  const int create_existing = FileSystem::KernelOpen("/app0/data.bin", 0x0200, 0777);
  const int create_directory = FileSystem::KernelOpen("/app0/dir", 0x0200, 0777);
  Check(read >= 3 && create_existing >= 3 && create_directory >= 3 &&
            FileSystem::KernelClose(read) == OK && FileSystem::KernelClose(create_existing) == OK &&
            FileSystem::KernelClose(create_directory) == OK,
        "/app0 opens existing files and directories for reading, also with O_CREAT");
  const int write = FileSystem::KernelOpen("/hostapp/written.bin", 0x0601, 0666);
  Check(write >= 3 && FileSystem::KernelClose(write) == OK &&
            std::filesystem::exists(folder / "written.bin"),
        "the folder stays writable through another mount");

  const auto overlap_recovery = folder / "overlap-recovery";
  std::filesystem::create_directories(overlap_recovery);
  const auto overlap_backup = overlap_recovery / ".kyty-rename-0";
  const auto overlap_meta = overlap_recovery / ".kyty-rename-0.meta";
  const auto overlap_source = overlap_recovery / "source";
  Common::File overlap_backup_file;
  Common::File overlap_source_file;
  Common::File overlap_meta_file;
  Check(overlap_backup_file.Create(overlap_backup) &&
            overlap_source_file.Create(overlap_source) &&
            overlap_meta_file.Create(overlap_meta),
        "create overlapping read-only mount recovery fixtures");
  overlap_backup_file.Close();
  overlap_source_file.Close();
  const std::string overlap_destination_name = "restored.dat";
  const std::string overlap_source_string = Common::PathToString(overlap_source);
  sys_file_identity_t overlap_source_identity {};
  const bool overlap_source_known =
      SysFileGetEntryIdentity(overlap_source, overlap_source_identity);
  sys_file_identity_t overlap_backup_identity {};
  const bool overlap_backup_identity_known =
      SysFileGetEntryIdentity(overlap_backup, overlap_backup_identity);
  const std::string overlap_meta_contents =
      "kyty-rename-v2\nstate=staged\nsource_identity=" +
      std::string(overlap_source_known ? "1" : "0") + "\nsource_device=" +
      std::to_string(overlap_source_identity.device) + "\nsource_inode=" +
      std::to_string(overlap_source_identity.inode) + "\nbackup_identity=" +
      std::string(overlap_backup_identity_known ? "1" : "0") + "\nbackup_device=" +
      std::to_string(overlap_backup_identity.device) + "\nbackup_inode=" +
      std::to_string(overlap_backup_identity.inode) + "\ndestination_length=" +
      std::to_string(overlap_destination_name.size()) + "\nsource_length=" +
      std::to_string(overlap_source_string.size()) + "\n" + overlap_destination_name +
      overlap_source_string;
  uint32_t overlap_written = 0;
  overlap_meta_file.Write(overlap_meta_contents.data(),
                          static_cast<uint32_t>(overlap_meta_contents.size()),
                          &overlap_written);
  overlap_meta_file.Close();
  Check(FileSystem::KernelRename("/hostapp/overlap-recovery/source",
                                 "/hostapp/overlap-recovery/other-destination") == OK &&
            std::filesystem::is_regular_file(overlap_recovery / overlap_destination_name) &&
            !std::filesystem::exists(overlap_backup) &&
            !std::filesystem::exists(overlap_meta) &&
            std::filesystem::is_regular_file(overlap_recovery / "other-destination"),
        "recovery runs when a writable mount overlaps a read-only mount");
  const auto overlap_pending = folder / "overlap-pending";
  Check(CreateRenameRecoveryFixture(overlap_pending, "pending.dat"),
        "create read-only pending recovery fixtures");
  const auto pending_backup = overlap_pending / ".kyty-rename-0";
  const auto pending_meta = overlap_pending / ".kyty-rename-0.meta";
  const auto pending_destination = overlap_pending / "pending.dat";
  FileSystem::FileStat pending_stat {};
  Check(FileSystem::KernelUtimes("/app0/overlap-pending/pending.dat", nullptr) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelTruncate("/app0/overlap-pending/pending.dat", 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelOpen("/app0/overlap-pending/pending.dat", 0, 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat("/app0/overlap-pending/pending.dat", &pending_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelCheckReachability("/app0/overlap-pending/pending.dat") ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            std::filesystem::exists(pending_backup) &&
            std::filesystem::exists(pending_meta) &&
            !std::filesystem::exists(pending_destination),
        "read-only mounts skip pending rename recovery for absent destinations");
  const int pending_dir_fd = FileSystem::KernelOpen("/app0/overlap-pending", 0x00020000, 0);
  Check(pending_dir_fd >= 3 && FileSystem::KernelClose(pending_dir_fd) == OK &&
            std::filesystem::exists(pending_backup) &&
            std::filesystem::exists(pending_meta) &&
            !std::filesystem::exists(pending_destination),
        "read-only directory open skips pending rename recovery");
  const int recovered_pending =
      FileSystem::KernelOpen("/hostapp/overlap-pending/pending.dat", 0, 0);
  Check(recovered_pending >= 3 && FileSystem::KernelClose(recovered_pending) == OK &&
            std::filesystem::is_regular_file(pending_destination) &&
            !std::filesystem::exists(pending_backup) &&
            !std::filesystem::exists(pending_meta),
        "writable alias reconciles pending rename recovery");
  std::filesystem::remove_all(overlap_pending);

  Check(CreateRenameRecoveryFixture(overlap_pending, "pending.dat"),
        "recreate read-only pending recovery fixtures");
  Common::File pending_destination_file;
  Check(pending_destination_file.Create(pending_destination),
        "create existing pending destination fixture");
  pending_destination_file.Close();
  Check(FileSystem::KernelUtimes("/app0/overlap-pending/pending.dat", nullptr) == ReadOnly &&
            FileSystem::KernelTruncate("/app0/overlap-pending/pending.dat", 0) == ReadOnly &&
            FileSystem::KernelStat("/app0/overlap-pending/pending.dat", &pending_stat) == OK &&
            FileSystem::KernelCheckReachability("/app0/overlap-pending/pending.dat") == OK &&
            std::filesystem::exists(pending_backup) &&
            std::filesystem::exists(pending_meta),
        "read-only mounts skip pending rename recovery for existing destinations");
  const int pending_read_fd =
      FileSystem::KernelOpen("/app0/overlap-pending/pending.dat", 0, 0);
  const int pending_existing_dir_fd =
      FileSystem::KernelOpen("/app0/overlap-pending", 0x00020000, 0);
  Check(pending_read_fd >= 3 && pending_existing_dir_fd >= 3 &&
            FileSystem::KernelClose(pending_read_fd) == OK &&
            FileSystem::KernelClose(pending_existing_dir_fd) == OK &&
            std::filesystem::exists(pending_backup) &&
            std::filesystem::exists(pending_meta),
        "read-only opens skip pending rename recovery for existing destinations");
  std::filesystem::remove_all(overlap_pending);
  FileSystem::Umount("/hostapp");
  FileSystem::Umount("/app0");
}

void CheckArchiveMount(const std::filesystem::path &root) {
  const auto archive = root / u8"game-日本語.zar";
  std::vector<uint8_t> payload(2 * 64 * 1024 + 33);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>(i * 37 + 11);
  }
  Check(ArchiveTests::CreateArchive(archive, payload), "create mounted archive fixture");
  const auto archive_root = Common::MakeArchivePath(archive);
  const auto host_member = archive_root / "assets/subdir/data.bin";
  constexpr char GuestMember[] = "/app0/assets/subdir/data.bin";
  FileSystem::Mount(archive_root, "/app0");
  Check(FileSystem::GetRealFilename(GuestMember) == host_member &&
            FileSystem::GetRealFilename("/app01/eboot.bin").empty(),
        "resolve archive mounts at path-component boundaries");
  Check(FileSystem::KernelOpen("/app0/../outside.bin", 0, 0) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelOpen("/app0/missing.bin", 0, 0) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "reject traversal outside an archive and missing members");

  FileSystem::FileStat path_stat{}, descriptor_stat{};
  Check(FileSystem::KernelStat(GuestMember, &path_stat) == OK &&
            path_stat.st_size == payload.size() &&
            path_stat.st_size == Common::File::Size(host_member) &&
            FileSystem::KernelCheckReachability(GuestMember) == OK,
        "archive path stat and reachability agree with Common::File");
  FileSystem::FileStat archive_qualification_stat {};
  Check(FileSystem::KernelStat("/app0/assets/subdir/data.bin/",
                               &archive_qualification_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat("/app0/assets/subdir/data.bin/.",
                                   &archive_qualification_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat("/app0/assets/subdir/",
                                   &archive_qualification_stat) == OK &&
            FileSystem::KernelStat("/app0/assets/subdir/.",
                                   &archive_qualification_stat) == OK,
        "archive member stat enforces directory qualification for trailing separators");
  const int fd = FileSystem::KernelOpen("/app0/ASSETS/subdir/DATA.BIN", 0, 0);
  Check(fd >= 3 && FileSystem::KernelFstat(fd, &descriptor_stat) == OK &&
            descriptor_stat.st_size == path_stat.st_size &&
            descriptor_stat.st_mode == path_stat.st_mode,
        "case-insensitive archive open and descriptor stat agree");
  std::array<uint8_t, 97> bytes{};
  constexpr int64_t Offset = 64 * 1024 - 19;
  Check(FileSystem::KernelPread(fd, bytes.data(), bytes.size(), Offset) == bytes.size() &&
            std::equal(bytes.begin(), bytes.end(), payload.begin() + Offset) &&
            FileSystem::KernelLseek(fd, 0, 1) == 0,
        "archive pread crosses a compression block without moving position");
  Check(FileSystem::KernelLseek(fd, Offset, 0) == Offset &&
            FileSystem::KernelRead(fd, bytes.data(), bytes.size()) == bytes.size() &&
            std::equal(bytes.begin(), bytes.end(), payload.begin() + Offset) &&
            FileSystem::KernelLseek(fd, 0, 1) == Offset + bytes.size(),
        "archive seek and sequential read share descriptor position");
  Check(FileSystem::KernelLseek(fd, -9, 2) == payload.size() - 9 &&
            FileSystem::KernelRead(fd, bytes.data(), bytes.size()) == 9 &&
            std::equal(bytes.begin(), bytes.begin() + 9, payload.end() - 9) &&
            FileSystem::KernelRead(fd, bytes.data(), bytes.size()) == 0,
        "archive reads stop at the member boundary");
  Check(FileSystem::KernelFsync(fd) == OK &&
            FileSystem::KernelLseek(fd, 0, 1) == payload.size(),
        "fsync succeeds on an immutable archive member without changing its offset");
  Check(FileSystem::KernelWrite(fd, bytes.data(), 1) ==
            Libs::LibKernel::KERNEL_ERROR_EBADF &&
            FileSystem::KernelPwrite(fd, bytes.data(), 1, 0) ==
            Libs::LibKernel::KERNEL_ERROR_EBADF &&
            FileSystem::KernelFtruncate(fd, 0) ==
            Libs::LibKernel::KERNEL_ERROR_EBADF,
        "archive read-only descriptors reject write and truncate");
  Check(FileSystem::KernelTruncate(GuestMember, 0) ==
            Libs::LibKernel::KERNEL_ERROR_EROFS &&
            FileSystem::KernelFstat(fd, &descriptor_stat) == OK &&
            descriptor_stat.st_size == payload.size() &&
            FileSystem::KernelLseek(fd, 0, 1) == payload.size(),
        "path truncate rejects a read-only archive and preserves its member");
  const Libs::LibKernel::KernelTimeval archive_times[2] {{1600000000, 0}, {1700000000, 0}};
  Check(FileSystem::KernelUtimes(GuestMember, archive_times) ==
            Libs::LibKernel::KERNEL_ERROR_EROFS &&
            FileSystem::KernelUtimes("/app0/missing.bin", archive_times) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelTruncate("/app0/missing.bin", 0) ==
            Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "timestamp and truncate updates reject archive members");

  const auto unicode_guest = std::string("/app0/") + std::string(ArchiveTests::UnicodeFilename);
  const int unicode = FileSystem::KernelOpen(unicode_guest.c_str(), 0, 0);
  Check(unicode >= 3 && FileSystem::KernelRead(unicode, bytes.data(), bytes.size()) ==
            ArchiveTests::Eboot.size() &&
            std::memcmp(bytes.data(), ArchiveTests::Eboot.data(), ArchiveTests::Eboot.size()) == 0,
        "open and read a Unicode archive member");
  Check(FileSystem::KernelClose(unicode) == OK, "close Unicode archive member");

  Common::File archive_directory;
  Check(archive_directory.OpenDirectory(archive_root) &&
            archive_directory.GetDirEntries().has_value() &&
            archive_directory.GetTimes().has_value(),
        "archive directory handle lists entries and reports times");
  Common::File missing_archive_directory;
  Common::File file_archive_directory;
  Check(!missing_archive_directory.OpenDirectory(archive_root / "missing") &&
            !file_archive_directory.OpenDirectory(archive_root / "assets/subdir/data.bin"),
        "archive directory open validates directory metadata");
  const auto assets_mount = Common::MakeArchivePath(archive, "assets/");
  FileSystem::Mount(assets_mount, "/arc");
  const int archive_traversal_fd =
      FileSystem::KernelOpen("/arc/subdir/../subdir/data.bin", 0, 0);
  Check(archive_traversal_fd >= 3 &&
            FileSystem::KernelClose(archive_traversal_fd) == OK,
        "archive mount with trailing separator supports parent traversal");
  FileSystem::Umount("/arc");
#ifndef _WIN32
  const auto native_archive_root = root / "native-archive-mount";
  Check(std::filesystem::create_directories(native_archive_root),
        "create native archive mount fixture directory");
  const auto outside_archive = root / "outside-archive.zar";
  const auto inside_archive = native_archive_root / "inside.zar";
  const auto escape_archive = native_archive_root / "escape.zar";
  std::error_code native_archive_error;
  std::filesystem::copy_file(archive, outside_archive, native_archive_error);
  std::filesystem::copy_file(archive, inside_archive, native_archive_error);
  std::filesystem::create_symlink(outside_archive, escape_archive, native_archive_error);
  const auto native_escape = native_archive_root / "escape";
  std::filesystem::create_symlink(outside_archive, native_escape, native_archive_error);
  Check(!native_archive_error,
        "create native archive fixture copies and symlinks");
  if (!native_archive_error) {
    FileSystem::Mount(native_archive_root, "/native");
    const int escaped_archive = FileSystem::KernelOpen("/native/escape.zar!/eboot.bin", 0, 0);
    const int contained_archive = FileSystem::KernelOpen("/native/inside.zar!/eboot.bin", 0, 0);
    Check(escaped_archive == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              FileSystem::KernelOpen("/native/inside.zar!/../escape", 1, 0) ==
                  Libs::LibKernel::KERNEL_ERROR_ENOENT &&
              contained_archive >= 3 && FileSystem::KernelClose(contained_archive) == OK,
          "native mount archive spellings cannot follow symlinks outside the mount");
    const auto native_inside_dir = native_archive_root / "inside.zar!";
    const auto native_outside_assets = root / "outside-native-assets";
    std::error_code native_assets_error;
    std::filesystem::create_directories(native_outside_assets / "subdir",
                                        native_assets_error);
    std::filesystem::create_directory(native_inside_dir, native_assets_error);
    Check(!native_assets_error, "create native archive member fixture directories");
    if (!native_assets_error) {
      std::filesystem::create_directory_symlink(native_outside_assets,
                                                native_inside_dir / "assets",
                                                native_assets_error);
      Check(!native_assets_error, "create native archive member symlink");
    }
    if (!native_assets_error) {
      const int contained_member =
          FileSystem::KernelOpen("/native/inside.zar!/assets/subdir/data.bin", 0, 0);
      std::vector<uint8_t> native_member_payload(payload.size());
      Check(contained_member >= 3 &&
                FileSystem::KernelRead(contained_member, native_member_payload.data(),
                                       native_member_payload.size()) ==
                    static_cast<int64_t>(native_member_payload.size()) &&
                native_member_payload == payload,
            "native archive members ignore unrelated native member-name symlinks");
      if (contained_member >= 3) {
        FileSystem::KernelClose(contained_member);
      }
      Check(FileSystem::KernelOpen("/native/escape.zar!/eboot.bin", 0, 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT,
            "native archive host symlink escapes remain rejected");
      const auto native_outside_file = native_outside_assets / "subdir" / "outside.bin";
      Common::File native_outside_fixture;
      Check(native_outside_fixture.Create(native_outside_file),
            "create outside native archive symlink target file");
      native_outside_fixture.Close();
      const auto native_outside_empty_dir = native_outside_assets / "empty-dir";
      std::error_code native_mutation_error;
      Check(std::filesystem::create_directory(native_outside_empty_dir,
                                              native_mutation_error) &&
                !native_mutation_error,
            "create outside native archive symlink target directory");
      const auto native_native_source = native_archive_root / "native-rename-source.bin";
      Common::File native_rename_fixture;
      Check(native_rename_fixture.Create(native_native_source),
            "create native rename fixture");
      native_rename_fixture.Close();
      Check(FileSystem::KernelUnlink("/native/inside.zar!/assets/subdir/outside.bin") ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
                std::filesystem::is_regular_file(native_outside_file),
            "native archive-spelled unlink rejects outside symlink target");
      Check(FileSystem::KernelMkdir("/native/inside.zar!/assets/created-outside", 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
                !std::filesystem::exists(native_outside_assets / "created-outside"),
            "native archive-spelled mkdir rejects outside symlink target");
      Check(FileSystem::KernelMkdir("/native/inside.zar!/assets", 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EEXIST &&
                FileSystem::KernelMkdir("/native/inside.zar!/missing-dir", 0777) ==
                    Libs::LibKernel::KERNEL_ERROR_EROFS,
            "native archive mkdir reports EEXIST for an existing member and EROFS for a "
            "missing member");
      Check(FileSystem::KernelRmdir("/native/inside.zar!/assets/empty-dir") ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
                std::filesystem::is_directory(native_outside_empty_dir),
            "native archive-spelled rmdir rejects outside symlink target");
      Check(FileSystem::KernelRename("/native/inside.zar!/assets/subdir/outside.bin",
                                     "/native/renamed-from-archive.bin") ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
                std::filesystem::is_regular_file(native_outside_file) &&
                !std::filesystem::exists(native_archive_root / "renamed-from-archive.bin"),
            "native archive-spelled rename source rejects outside symlink target");
      Check(FileSystem::KernelRename("/native/native-rename-source.bin",
                                     "/native/inside.zar!/assets/renamed-from-native.bin") ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
                std::filesystem::is_regular_file(native_native_source) &&
                !std::filesystem::exists(native_outside_assets / "renamed-from-native.bin"),
            "native rename to archive-spelled path rejects outside symlink target");
      std::filesystem::remove(native_native_source, native_mutation_error);
      std::filesystem::remove(native_outside_file, native_mutation_error);
      std::filesystem::remove(native_outside_empty_dir, native_mutation_error);
    }
    const auto native_marker_target = native_archive_root / "native-marker-target";
    const auto native_marker_file = native_marker_target / "eboot.bin";
    const auto native_marker_archive = native_archive_root / "marker.zar";
    const auto native_marker_symlink = native_archive_root / "marker.zar!";
    const std::vector<uint8_t> native_marker_payload(ArchiveTests::Eboot.size() + 32, 0x5a);
    std::error_code native_marker_error;
    Check(std::filesystem::create_directories(native_marker_target, native_marker_error) &&
              !native_marker_error,
          "create native archive marker symlink target directory");
    if (!native_marker_error) {
      std::ofstream native_marker_stream(native_marker_file,
                                         std::ios::binary | std::ios::trunc);
      native_marker_stream.write(
          reinterpret_cast<const char *>(native_marker_payload.data()),
          static_cast<std::streamsize>(native_marker_payload.size()));
      Check(native_marker_stream.good(), "write native archive marker target file");
      native_marker_stream.close();
    }
    std::filesystem::copy_file(archive, native_marker_archive, native_marker_error);
    Check(!native_marker_error, "copy native archive marker fixture");
    if (!native_marker_error) {
      std::filesystem::create_directory_symlink(native_marker_target, native_marker_symlink,
                                                native_marker_error);
      Check(!native_marker_error, "create native archive marker symlink");
    }
    if (!native_marker_error) {
      const auto read_native_marker_target = [&]() {
        std::ifstream stream(native_marker_file, std::ios::binary);
        stream.seekg(0, std::ios::end);
        const auto size = stream.tellg();
        stream.seekg(0, std::ios::beg);
        std::vector<uint8_t> contents(
            static_cast<size_t>(size < 0 ? 0 : static_cast<std::streamoff>(size)));
        if (!contents.empty()) {
          stream.read(reinterpret_cast<char *>(contents.data()),
                      static_cast<std::streamsize>(contents.size()));
        }
        return contents;
      };
      const int marker_fd = FileSystem::KernelOpen("/native/marker.zar!/eboot.bin", 0, 0);
      std::vector<uint8_t> marker_bytes(ArchiveTests::Eboot.size());
      Check(marker_fd >= 3 &&
                FileSystem::KernelRead(marker_fd, marker_bytes.data(), marker_bytes.size()) ==
                    static_cast<int64_t>(marker_bytes.size()) &&
                std::memcmp(marker_bytes.data(), ArchiveTests::Eboot.data(),
                            ArchiveTests::Eboot.size()) == 0 &&
                marker_bytes != native_marker_payload,
            "native archive marker component resolves to the archive member");
      if (marker_fd >= 3) {
        FileSystem::KernelClose(marker_fd);
      }
      const int marker_write_fd =
          FileSystem::KernelOpen("/native/marker.zar!/eboot.bin", 0x401, 0);
      Check(marker_write_fd < 0 && read_native_marker_target() == native_marker_payload,
            "native archive marker open rejects write and truncate");
      if (marker_write_fd >= 3) {
        FileSystem::KernelClose(marker_write_fd);
      }
      Check(FileSystem::KernelTruncate("/native/marker.zar!/eboot.bin", 0) ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
                read_native_marker_target() == native_marker_payload,
            "native archive marker truncate rejects mutation and preserves native target");
    }
    std::filesystem::remove(native_marker_symlink, native_marker_error);
    std::filesystem::remove(native_marker_archive, native_marker_error);
    std::filesystem::remove_all(native_marker_target, native_marker_error);
    FileSystem::Umount("/native");
    std::filesystem::remove_all(native_inside_dir, native_assets_error);
    std::filesystem::remove_all(native_outside_assets, native_assets_error);
  }
  // Parent traversal inside an archive keeps the path virtual even when an unrelated native
  // directory symlink spelled like the archive marker lives beside the mount root.
  {
    const auto dotdot_root = root / "archive-dotdot-native";
    const auto dotdot_inner = dotdot_root / "inner";
    const auto dotdot_outside = dotdot_root / "outside";
    std::error_code dotdot_error;
    std::filesystem::create_directories(dotdot_inner, dotdot_error);
    std::filesystem::create_directories(dotdot_outside / "assets" / "subdir", dotdot_error);
    const auto dotdot_archive = dotdot_inner / "game.zar";
    std::filesystem::copy_file(archive, dotdot_archive, dotdot_error);
    std::filesystem::create_directory_symlink(dotdot_outside, dotdot_inner / "game.zar!",
                                              dotdot_error);
    Check(!dotdot_error, "create native archive marker char directory traversal fixture");
    if (!dotdot_error) {
      FileSystem::Mount(dotdot_inner, "/dotdot");
      const int dotdot_fd =
          FileSystem::KernelOpen("/dotdot/game.zar!/sce_sys/../assets/subdir/data.bin", 0, 0);
      const int dotdot_direct_fd =
          FileSystem::KernelOpen("/dotdot/game.zar!/assets/subdir/data.bin", 0, 0);
      Check(dotdot_fd >= 3 && dotdot_direct_fd >= 3 &&
                FileSystem::KernelClose(dotdot_fd) == OK &&
                FileSystem::KernelClose(dotdot_direct_fd) == OK &&
                FileSystem::GetRealFilename(
                    "/dotdot/game.zar!/sce_sys/../assets/subdir/data.bin") ==
                    dotdot_inner / "game.zar!" / "assets" / "subdir" / "data.bin",
            "parent traversal inside a virtual archive ignores an unrelated native marker "
            "directory symlink");
      FileSystem::Umount("/dotdot");
    }
    std::filesystem::remove_all(dotdot_root, dotdot_error);
  }
  const auto handle_archive = root / "archive-handle.zar";
  std::error_code handle_error;
  std::filesystem::copy_file(archive, handle_archive, handle_error);
  Check(!handle_error, "create archive handle fixture");
  if (!handle_error) {
    const auto handle_archive_root = Common::MakeArchivePath(handle_archive);
    Common::File archive_handle_dir;
    Check(archive_handle_dir.OpenDirectory(handle_archive_root) &&
              !archive_handle_dir.IsInvalid(),
          "open archive directory handle fixture");
    const auto handle_times_before = archive_handle_dir.GetTimes();
    const auto handle_entries_before = archive_handle_dir.GetDirEntries();
    const auto moved_archive = root / "archive-handle.zar.moved";
    std::filesystem::rename(handle_archive, moved_archive, handle_error);
    Check(!handle_error, "move archive handle host file");
    if (!handle_error) {
      const auto handle_times_after = archive_handle_dir.GetTimes();
      const auto handle_entries_after = archive_handle_dir.GetDirEntries();
      Check(handle_times_before && handle_times_after &&
                handle_times_before->write_ns == handle_times_after->write_ns &&
                handle_times_before->access_ns == handle_times_after->access_ns &&
                handle_entries_before && handle_entries_after &&
                handle_entries_before->size() == handle_entries_after->size(),
            "archive directory times and listing use the retained archive handle");
      std::filesystem::rename(moved_archive, handle_archive, handle_error);
      Check(!handle_error, "restore archive handle host file");
    }
    const auto replacement_archive = root / "archive-replacement.zar";
    std::error_code replacement_error;
    std::filesystem::copy_file(archive, replacement_archive, replacement_error);
    Check(!replacement_error, "create archive replacement fixture");
    if (!replacement_error) {
      SetUnixWriteTime(replacement_archive, 1600000000000000000);
      std::filesystem::rename(replacement_archive, handle_archive, replacement_error);
      Check(!replacement_error, "replace archive handle host file");
      if (!replacement_error) {
        Common::File second_archive_dir;
        const auto opened = second_archive_dir.OpenDirectory(handle_archive_root);
        const auto second_times = second_archive_dir.GetTimes();
        const auto second_entries = second_archive_dir.GetDirEntries();
        const auto first_after = archive_handle_dir.GetTimes();
        Check(opened && second_times && second_times->write_ns == 1600000000000000000 &&
                  second_entries && handle_entries_before &&
                  second_entries->size() == handle_entries_before->size() &&
                  handle_times_before && first_after &&
                  first_after->write_ns == handle_times_before->write_ns,
              "new archive directory handle binds to the replacement archive object");
        std::filesystem::remove(handle_archive, replacement_error);
      } else {
        std::filesystem::remove(replacement_archive, replacement_error);
      }
    }
    std::filesystem::remove(handle_archive, handle_error);
  }
  const auto live_archive = root / "live-archive.zar";
  std::vector<uint8_t> live_payload(320);
  for (size_t i = 0; i < live_payload.size(); ++i) {
    live_payload[i] = static_cast<uint8_t>(i * 13 + 5);
  }
  const std::array<uint8_t, 19> live_replacement_payload {
      0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a,
      0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53};
  const auto live_replacement_source = root / "live-replacement-source";
  const auto live_replacement = root / "live-replacement.zar";
  constexpr int64_t live_generation_a_write_ns = 1550000000000000000;
  constexpr int64_t live_generation_b_write_ns = 1650000000000000000;
  const bool live_archive_created = ArchiveTests::CreateArchive(live_archive, live_payload);
  Check(live_archive_created, "create live archive fixture");
  std::error_code live_error;
  const bool live_replacement_dirs =
      std::filesystem::create_directories(live_replacement_source / "assets/subdir",
                                          live_error) &&
      !live_error;
  Check(live_replacement_dirs, "create live replacement archive directories");
  if (live_archive_created && live_replacement_dirs) {
    SetUnixWriteTime(live_archive, live_generation_a_write_ns);
    Common::File live_data;
    Common::File live_extra;
    uint32_t live_written = 0;
    Check(live_data.Create(live_replacement_source / "assets/subdir/data.bin") &&
              live_extra.Create(live_replacement_source / "replacement.bin"),
          "create live replacement archive fixtures");
    live_data.Write(live_replacement_payload.data(),
                    static_cast<uint32_t>(live_replacement_payload.size()), &live_written);
    live_data.Close();
    live_extra.Write(live_replacement_payload.data(), 7, &live_written);
    live_extra.Close();
    const bool packed = Common::PackArchive(live_replacement_source, live_replacement,
                                            [](uint64_t, uint64_t) { return true; });
    Check(packed, "pack replacement archive");
    if (packed) {
      SetUnixWriteTime(live_replacement, live_generation_b_write_ns);
      const auto live_archive_root = Common::MakeArchivePath(live_archive);
      const auto live_expected_entries = Common::File::GetDirEntries(live_archive_root);
      FileSystem::Mount(live_archive_root, "/live");
      constexpr std::string_view LiveGuest = "/live/assets/subdir/data.bin";
      const int live_fd = FileSystem::KernelOpen(LiveGuest.data(), 0, 0);
      FileSystem::FileStat live_stat {};
      std::array<uint8_t, 16> live_bytes {};
      Check(live_fd >= 3 &&
                FileSystem::KernelStat(LiveGuest.data(), &live_stat) == OK &&
                live_stat.st_size == static_cast<int64_t>(live_payload.size()) &&
                FileSystem::KernelRead(live_fd, live_bytes.data(), live_bytes.size()) ==
                    static_cast<int64_t>(live_bytes.size()) &&
                std::equal(live_bytes.begin(), live_bytes.end(), live_payload.begin()),
            "open and read a member from a live archive mount");
      std::error_code live_replace_error;
      std::filesystem::rename(live_replacement, live_archive, live_replace_error);
      Check(!live_replace_error, "replace the live archive host file");
      if (!live_replace_error) {
        Check(FileSystem::KernelPread(live_fd, live_bytes.data(), live_bytes.size(), 0) ==
                      static_cast<int64_t>(live_bytes.size()) &&
                  std::equal(live_bytes.begin(), live_bytes.end(), live_payload.begin()),
              "existing live archive descriptor retains generation A");
        FileSystem::FileStat replaced_stat {};
        Check(FileSystem::KernelStat(LiveGuest.data(), &replaced_stat) == OK &&
                  replaced_stat.st_size == static_cast<int64_t>(live_payload.size()),
              "live archive stat retains generation A after host replacement");
        const int fresh_fd = FileSystem::KernelOpen(LiveGuest.data(), 0, 0);
        std::array<uint8_t, 16> fresh_bytes {};
        Check(fresh_fd >= 3 &&
                  FileSystem::KernelRead(fresh_fd, fresh_bytes.data(), fresh_bytes.size()) ==
                      static_cast<int64_t>(fresh_bytes.size()) &&
                  std::equal(fresh_bytes.begin(), fresh_bytes.end(), live_payload.begin()),
              "fresh open through live archive mount retains generation A");
        if (fresh_fd >= 3) {
          FileSystem::KernelClose(fresh_fd);
        }
        FileSystem::FileStat live_dir_stat {};
        Check(FileSystem::KernelStat("/live/", &live_dir_stat) == OK &&
                  live_dir_stat.st_mtim.tv_sec == 1550000000 &&
                  live_dir_stat.st_mtim.tv_nsec == 0,
              "live archive stat retains generation A write time after host replacement");
        const int live_dir_fd = FileSystem::KernelOpen("/live/", 0x00020000, 0);
        FileSystem::FileStat live_dir_fd_stat {};
        Check(live_dir_fd >= 3 &&
                  FileSystem::KernelFstat(live_dir_fd, &live_dir_fd_stat) == OK &&
                  live_dir_fd_stat.st_mtim.tv_sec == 1550000000 &&
                  live_dir_fd_stat.st_mtim.tv_nsec == 0,
              "fresh live archive directory fstat retains generation A write time");
        std::array<char, 512> live_block {};
        std::set<std::string> live_names;
        bool live_listing_ok = live_dir_fd >= 3;
        while (live_listing_ok) {
          const int length =
              FileSystem::KernelGetdents(live_dir_fd, live_block.data(), live_block.size());
          if (length < 0) {
            live_listing_ok = false;
            break;
          }
          if (length == 0) {
            break;
          }
          for (size_t offset = 0; offset < static_cast<size_t>(length);) {
            if (static_cast<size_t>(length) - offset < 8) {
              live_listing_ok = false;
              break;
            }
            uint16_t record_length = 0;
            std::memcpy(&record_length, live_block.data() + offset + 4,
                        sizeof(record_length));
            const auto name_length = static_cast<uint8_t>(live_block[offset + 7]);
            if (record_length < 9 + name_length ||
                record_length > static_cast<size_t>(length) - offset) {
              live_listing_ok = false;
              break;
            }
            live_names.emplace(live_block.data() + offset + 8, name_length);
            offset += record_length;
          }
        }
        Check(live_listing_ok && live_expected_entries &&
                  live_names.size() == live_expected_entries->size() &&
                  std::all_of(live_expected_entries->begin(), live_expected_entries->end(),
                              [&](const auto &entry) {
                                return live_names.contains(entry.name);
                              }),
              "fresh directory open through live archive mount lists generation A entries");
        if (live_dir_fd >= 3) {
          FileSystem::KernelClose(live_dir_fd);
        }
        if (live_fd >= 3) {
          FileSystem::KernelClose(live_fd);
        }
        FileSystem::Umount("/live");
        FileSystem::Mount(live_archive_root, "/live");
        FileSystem::FileStat remount_stat {};
        const int remount_fd = FileSystem::KernelOpen(LiveGuest.data(), 0, 0);
        std::array<uint8_t, 19> remount_bytes {};
        Check(FileSystem::KernelStat(LiveGuest.data(), &remount_stat) == OK &&
                  remount_stat.st_size ==
                      static_cast<int64_t>(live_replacement_payload.size()) &&
                  remount_fd >= 3 &&
                  FileSystem::KernelRead(remount_fd, remount_bytes.data(),
                                         remount_bytes.size()) ==
                      static_cast<int64_t>(remount_bytes.size()) &&
                  std::equal(remount_bytes.begin(), remount_bytes.end(),
                             live_replacement_payload.begin()),
              "remounting the archive path serves replacement generation B");
        if (remount_fd >= 3) {
          FileSystem::KernelClose(remount_fd);
        }
        FileSystem::Umount("/live");
      } else {
        if (live_fd >= 3) {
          FileSystem::KernelClose(live_fd);
        }
        FileSystem::Umount("/live");
      }
    }
    std::filesystem::remove_all(live_replacement_source, live_error);
    std::filesystem::remove(live_archive, live_error);
    std::filesystem::remove(live_replacement, live_error);
  }

  const auto overlap_archive = root / "overlap-archive.zar";
  const auto overlap_replacement_source = root / "overlap-replacement-source";
  const auto overlap_replacement = root / "overlap-replacement.zar";
  std::vector<uint8_t> overlap_payload_a(128);
  for (size_t i = 0; i < overlap_payload_a.size(); ++i) {
    overlap_payload_a[i] = static_cast<uint8_t>(i * 17 + 3);
  }
  const std::vector<uint8_t> overlap_payload_b(19, 0x5a);
  constexpr std::string_view OverlapOnlyB = "only-b.bin";
  Check(ArchiveTests::CreateArchive(overlap_archive, overlap_payload_a),
        "create overlapping archive generation A");
  std::error_code overlap_error;
  Check(std::filesystem::create_directories(overlap_replacement_source / "assets/subdir",
                                            overlap_error) &&
            !overlap_error,
        "create overlapping replacement archive directories");
  Common::File overlap_data;
  Common::File overlap_only_b;
  uint32_t overlap_written = 0;
  Check(overlap_data.Create(overlap_replacement_source / "assets/subdir/data.bin") &&
            overlap_only_b.Create(overlap_replacement_source / OverlapOnlyB.data()),
        "create overlapping replacement archive fixtures");
  overlap_data.Write(overlap_payload_b.data(),
                     static_cast<uint32_t>(overlap_payload_b.size()), &overlap_written);
  overlap_data.Close();
  overlap_only_b.Write(OverlapOnlyB.data(), static_cast<uint32_t>(OverlapOnlyB.size()),
                       &overlap_written);
  overlap_only_b.Close();
  Check(Common::PackArchive(overlap_replacement_source, overlap_replacement,
                            [](uint64_t, uint64_t) { return true; }),
        "pack overlapping replacement archive generation B");
  const auto overlap_archive_root = Common::MakeArchivePath(overlap_archive);
  FileSystem::Mount(overlap_archive_root, "/first");
  const auto overlap_expected_a = Common::File::GetDirEntries(overlap_archive_root);
  Check(overlap_expected_a.has_value(), "enumerate overlapping archive generation A");
  std::set<std::string> overlap_first_expected;
  if (overlap_expected_a) {
    for (const auto &entry : *overlap_expected_a) {
      overlap_first_expected.insert(entry.name);
    }
  }
  std::filesystem::rename(overlap_replacement, overlap_archive, overlap_error);
  Check(!overlap_error, "replace overlapping archive host file");
  FileSystem::Mount(overlap_archive_root, "/second");
  const auto read_guest_directory = [](const char *guest_path, bool *ok) {
    std::set<std::string> names;
    *ok = true;
    const int fd = FileSystem::KernelOpen(guest_path, 0x00020000, 0);
    if (fd < 3) {
      *ok = false;
      return names;
    }
    std::array<char, 512> block {};
    for (;;) {
      const int length = FileSystem::KernelGetdents(fd, block.data(), block.size());
      if (length < 0) {
        *ok = false;
        break;
      }
      if (length == 0) {
        break;
      }
      for (size_t offset = 0; offset < static_cast<size_t>(length);) {
        if (static_cast<size_t>(length) - offset < 8) {
          *ok = false;
          break;
        }
        uint16_t record_length = 0;
        std::memcpy(&record_length, block.data() + offset + 4, sizeof(record_length));
        const auto name_length = static_cast<uint8_t>(block[offset + 7]);
        if (record_length < 9 + name_length ||
            record_length > static_cast<size_t>(length) - offset) {
          *ok = false;
          break;
        }
        names.emplace(block.data() + offset + 8, name_length);
        offset += record_length;
      }
      if (!*ok) {
        break;
      }
    }
    FileSystem::KernelClose(fd);
    return names;
  };
  FileSystem::FileStat overlap_stat {};
  const int overlap_first_fd =
      FileSystem::KernelOpen("/first/assets/subdir/data.bin", 0, 0);
  std::array<uint8_t, 16> overlap_first_bytes {};
  Check(overlap_first_fd >= 3 &&
            FileSystem::KernelStat("/first/assets/subdir/data.bin", &overlap_stat) == OK &&
            overlap_stat.st_size ==
                static_cast<int64_t>(overlap_payload_a.size()) &&
            FileSystem::KernelRead(overlap_first_fd, overlap_first_bytes.data(),
                                   overlap_first_bytes.size()) ==
                static_cast<int64_t>(overlap_first_bytes.size()) &&
            std::equal(overlap_first_bytes.begin(), overlap_first_bytes.end(),
                       overlap_payload_a.begin()),
        "first overlapping archive mount serves generation A stat and read");
  const int overlap_second_fd =
      FileSystem::KernelOpen("/second/assets/subdir/data.bin", 0, 0);
  std::array<uint8_t, 19> overlap_second_bytes {};
  Check(overlap_second_fd >= 3 &&
            FileSystem::KernelStat("/second/assets/subdir/data.bin", &overlap_stat) == OK &&
            overlap_stat.st_size ==
                static_cast<int64_t>(overlap_payload_b.size()) &&
            FileSystem::KernelRead(overlap_second_fd, overlap_second_bytes.data(),
                                   overlap_second_bytes.size()) ==
                static_cast<int64_t>(overlap_second_bytes.size()) &&
            std::equal(overlap_second_bytes.begin(), overlap_second_bytes.end(),
                       overlap_payload_b.begin()),
        "second overlapping archive mount serves generation B stat and read");
  const int overlap_only_b_fd = FileSystem::KernelOpen("/second/only-b.bin", 0, 0);
  std::array<char, 10> overlap_only_b_bytes {};
  Check(overlap_only_b_fd >= 3 &&
            FileSystem::KernelRead(overlap_only_b_fd, overlap_only_b_bytes.data(),
                                   overlap_only_b_bytes.size()) ==
                static_cast<int64_t>(OverlapOnlyB.size()) &&
            std::string_view(overlap_only_b_bytes.data(), OverlapOnlyB.size()) == OverlapOnlyB &&
            FileSystem::KernelOpen("/first/only-b.bin", 0, 0) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelStat("/first/only-b.bin", &overlap_stat) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT,
        "generation B-only member opens only through the second overlapping mount");
  bool overlap_first_list_ok = false;
  const auto overlap_first_names = read_guest_directory("/first/", &overlap_first_list_ok);
  bool overlap_second_list_ok = false;
  const auto overlap_second_names = read_guest_directory("/second/", &overlap_second_list_ok);
  Check(overlap_first_list_ok && overlap_first_names == overlap_first_expected &&
            overlap_first_names.contains("eboot.bin") &&
            !overlap_first_names.contains("only-b.bin"),
        "first overlapping archive mount lists generation A");
  Check(overlap_second_list_ok && overlap_second_names.contains("only-b.bin") &&
            !overlap_second_names.contains("eboot.bin"),
        "second overlapping archive mount lists generation B");
  if (overlap_first_fd >= 3) {
    FileSystem::KernelClose(overlap_first_fd);
  }
  if (overlap_second_fd >= 3) {
    FileSystem::KernelClose(overlap_second_fd);
  }
  if (overlap_only_b_fd >= 3) {
    FileSystem::KernelClose(overlap_only_b_fd);
  }
  FileSystem::Umount("/first");
  FileSystem::Umount("/second");
  std::filesystem::remove_all(overlap_replacement_source, overlap_error);
  std::filesystem::remove(overlap_archive, overlap_error);
  std::filesystem::remove(overlap_replacement, overlap_error);
#endif
  const int directory = FileSystem::KernelOpen("/app0/", 0x00020000, 0);
  Check(directory >= 3, "open mounted archive directory");
  std::array<char, 512> block{};
  const auto expected_entries = Common::File::GetDirEntries(archive_root);
  Check(expected_entries.has_value(), "enumerate archive root");
  size_t entries_seen = 0;
  for (;;) {
    const int length = FileSystem::KernelGetdents(directory, block.data(), block.size());
    Check(length >= 0 && length <= block.size(), "read archive directory records");
    if (length == 0) {
      break;
    }
    for (size_t offset = 0; offset < static_cast<size_t>(length);) {
      uint16_t record_length = 0;
      Check(length - offset >= 8, "archive directory record header fits");
      std::memcpy(&record_length, block.data() + offset + 4, sizeof(record_length));
      const auto name_length = static_cast<uint8_t>(block[offset + 7]);
      Check(record_length >= 9 + name_length && record_length <= length - offset,
            "archive directory record fits");
      const std::string_view name(block.data() + offset + 8, name_length);
      Check(std::any_of(expected_entries->begin(), expected_entries->end(), [&](const auto &entry) {
        return entry.name == name && block[offset + 6] == (entry.is_file ? 8 : 4);
      }), "guest directory entry matches Common::File name and type");
      ++entries_seen;
      offset += record_length;
    }
  }
  Check(entries_seen == expected_entries->size(), "guest enumerates every archive directory entry");
  Check(FileSystem::KernelClose(directory) == OK, "close archive directory");

  for (const int flags : {1, 2, 0x0400}) {
    Check(FileSystem::KernelOpen(GuestMember, flags, 0777) ==
              Libs::LibKernel::KERNEL_ERROR_EROFS,
          "archive rejects write and truncate open flags");
  }
  const int existing = FileSystem::KernelOpen(GuestMember, 0x0200, 0777);
  Check(existing >= 3 && FileSystem::KernelClose(existing) == OK &&
            FileSystem::KernelOpen("/app0/new.bin", 0x0200, 0777) ==
                Libs::LibKernel::KERNEL_ERROR_EROFS &&
            FileSystem::KernelMkdir("/app0/assets", 0777) == Libs::LibKernel::KERNEL_ERROR_EEXIST,
        "archive opens members with O_CREAT and rejects creating new ones");
  Check(FileSystem::KernelUnlink(GuestMember) == Libs::LibKernel::KERNEL_ERROR_EROFS &&
            FileSystem::KernelMkdir("/app0/new-dir", 0777) == Libs::LibKernel::KERNEL_ERROR_EROFS &&
            FileSystem::KernelRmdir("/app0/assets") == Libs::LibKernel::KERNEL_ERROR_EROFS &&
            FileSystem::KernelRename(GuestMember, "/app0/renamed.bin") ==
                Libs::LibKernel::KERNEL_ERROR_EROFS,
        "archive mount rejects path mutations");
  FileSystem::Umount("/app0");
  Check(FileSystem::GetRealFilename(GuestMember).empty() &&
            FileSystem::KernelOpen(GuestMember, 0, 0) == Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            FileSystem::KernelLseek(fd, 0, 0) == 0 &&
            FileSystem::KernelRead(fd, bytes.data(), bytes.size()) == bytes.size() &&
            std::equal(bytes.begin(), bytes.end(), payload.begin()),
        "unmount hides archive paths while open descriptors retain the reader");
  Check(FileSystem::KernelClose(fd) == OK, "close last archive descriptor");
}

void CheckUnicodePaths(const std::filesystem::path &root) {
  constexpr std::string_view HostDirectory =
      "Test\xc3\xa9-\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e";
  constexpr std::string_view GuestFilename =
      "asset-\xc3\xa9-\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e.bin";

  const auto unicode_root =
      root / Common::PathFromUtf8(HostDirectory);
  const auto nested_root = unicode_root / "nested";

  Check(Common::File::CreateDirectories(nested_root),
        "create nested Unicode host directory");

  CheckMountRoot(nested_root);

  const auto native_file =
      nested_root / Common::PathFromUtf8(GuestFilename);

  Common::File fixture;
  Check(fixture.Create(native_file), "create Unicode filename");
  fixture.Close();

  const auto entries = Common::File::GetDirEntries(nested_root);
  Check(entries && std::any_of(entries->begin(), entries->end(), [&](const auto &entry) {
          return entry.is_file && entry.name == GuestFilename;
        }), "directory enumeration returns UTF-8 filenames");

  FileSystem::Mount(nested_root, "/app0");

  const auto guest_file =
      std::string("/app0/") + std::string(GuestFilename);

  Check(FileSystem::GetRealFilename(guest_file) == native_file,
        "resolve Unicode guest path");

  const int fd = FileSystem::KernelOpen(guest_file.c_str(), 0, 0);
  Check(fd >= 3, "open Unicode guest path");
  Check(FileSystem::KernelClose(fd) == OK,
        "close Unicode guest path");

  FileSystem::Umount("/app0");
}

void CheckUnicodeLogPath(const std::filesystem::path &root) {
  Config::ConfigOptions options;
  options.printf_direction = Config::LogDirection::File;
  options.printf_output_file = root / u8"logs-\u65e5\u672c\u8a9e-\U0001f600" / u8"log-\u00e9.txt";
  Config::Load(options);
  Log::Initialize();
  constexpr std::string_view Payload = "Unicode log path\n";
  Log::Write({}, Payload);
  Log::Flush();

  Common::File result(options.printf_output_file, Common::File::Mode::Read);
  Check(!result.IsInvalid(), "open Unicode log file");
  const auto data = result.ReadWholeBuffer();
  Check(data.size() == Payload.size() &&
            std::memcmp(data.data(), Payload.data(), data.size()) == 0,
        "Unicode log file contains output");
  options.printf_direction = Config::LogDirection::Silent;
  Config::Load(options);
  Log::Initialize();
}

void CheckDirectoryStream(const std::filesystem::path &root) {
  const auto directory = root / "directory-stream";
  Check(std::filesystem::create_directory(directory),
        "create seek fixture directory");
  for (int i = 0; i < 48; ++i) {
    Common::File fixture;
    Check(fixture.Create(directory / ("directory-entry-" + std::to_string(i))),
          "create enough entries to cross directory blocks");
    fixture.Close();
  }
  FileSystem::Mount(directory, "/app0");
  const int fd = FileSystem::KernelOpen("/app0/", 0, 0);
  Check(fd >= 3, "open directory as read-only asset");
  const auto end = FileSystem::KernelLseek(fd, 0, 2);
  Check(end > 512 && end % 512 == 0,
        "directory SEEK_END uses padded stream size");
  FileSystem::FileStat stat{};
  Check(FileSystem::KernelFstat(fd, &stat) == OK && stat.st_size == end &&
            stat.st_blksize == 0x10000,
        "directory stat agrees with seek and enumeration");
  Check(FileSystem::KernelStat("/app0/", &stat) == OK && stat.st_size == end &&
            stat.st_blocks == end / 512 && stat.st_blksize == 0x10000,
        "path and descriptor directory stat agree");
  std::vector<char> whole(stat.st_blksize);
  Check(FileSystem::KernelLseek(fd, 0, 0) == 0 &&
            FileSystem::KernelGetdents(fd, whole.data(), whole.size()) == end,
        "one getdents of st_blksize bytes reads the whole directory");
  Check(FileSystem::KernelLseek(fd, 0, 0) == 0,
        "rewind directory for asset read");
  std::vector<char> raw(static_cast<size_t>(end));
  Check(FileSystem::KernelRead(fd, raw.data(), raw.size()) == end &&
            FileSystem::KernelRead(fd, raw.data(), 1) == 0,
        "raw directory read reaches EOF");
  Check(FileSystem::KernelLseek(fd, -end, 1) == 0,
        "directory SEEK_CUR uses the position advanced by read");

  std::array<char, 512> block{};
  int64_t base = -1;
  std::set<uint32_t> filenos;
  size_t entries = 0;
  for (int64_t offset = 0; offset < end; offset += block.size()) {
    Check(FileSystem::KernelGetdirentries(fd, block.data(), block.size(),
                                          &base) == block.size() &&
              base == offset &&
              std::memcmp(block.data(), raw.data() + offset, block.size()) == 0,
          "directory enumeration shares raw bytes and reports each block "
          "position");
    for (size_t pos = 0; pos < block.size();) {
      Check(block.size() - pos >= 8, "directory record header fits");
      uint16_t length = 0;
      std::memcpy(&length, block.data() + pos + 4, sizeof(length));
      const auto name_length = static_cast<uint8_t>(block[pos + 7]);
      Check(length >= 9 + name_length && length <= block.size() - pos &&
                block[pos + 8 + name_length] == '\0',
            "directory entries remain complete within every block");
      uint32_t fileno = 0;
      std::memcpy(&fileno, block.data() + pos, sizeof(fileno));
      filenos.insert(fileno);
      entries++;
      pos += length;
    }
  }
  Check(entries > 2 && filenos.size() == entries,
        "directory entries carry distinct file numbers");
  Check(FileSystem::KernelGetdirentries(fd, block.data(), block.size(),
                                        &base) == 0 &&
            base == end,
        "directory enumeration reports EOF position");
  Check(FileSystem::KernelLseek(fd, 512, 0) == 512 &&
            FileSystem::KernelGetdirentries(fd, block.data(), block.size(),
                                            &base) == block.size() &&
            base == 512 &&
            std::memcmp(block.data(), raw.data() + 512, block.size()) == 0,
        "restore and reread a directory enumeration position");

  const auto position = FileSystem::KernelLseek(fd, 0, 1);
  Check(
      FileSystem::KernelLseek(fd, 0, 9) ==
              Libs::LibKernel::KERNEL_ERROR_EINVAL &&
          FileSystem::KernelLseek(fd, -1, 0) ==
              Libs::LibKernel::KERNEL_ERROR_EINVAL &&
          FileSystem::KernelLseek(fd, std::numeric_limits<int64_t>::min(), 1) ==
              Libs::LibKernel::KERNEL_ERROR_EINVAL &&
          FileSystem::KernelLseek(fd, std::numeric_limits<int64_t>::max(), 1) ==
              Libs::LibKernel::KERNEL_ERROR_EOVERFLOW &&
          FileSystem::KernelLseek(fd, 0, 1) == position,
      "invalid and overflowing directory seeks preserve the position");
  Check(FileSystem::KernelLseek(fd, -19, 2) == end - 19 &&
            FileSystem::KernelRead(fd, block.data(), block.size()) == 19 &&
            std::memcmp(block.data(), raw.data() + end - 19, 19) == 0,
        "raw directory reads support byte positions and stop at EOF");
  Check(FileSystem::KernelLseek(fd, 1, 0) == 1 &&
            FileSystem::KernelGetdents(fd, block.data(), block.size()) ==
                Libs::LibKernel::KERNEL_ERROR_EINVAL &&
            FileSystem::KernelLseek(fd, 0, 1) == 1,
        "directory enumeration rejects an incomplete record position");
  Check(FileSystem::KernelLseek(fd, 512, 2) == end + 512 &&
            FileSystem::KernelGetdirentries(fd, block.data(), block.size(),
                                            &base) ==
                Libs::LibKernel::KERNEL_ERROR_EINVAL &&
            FileSystem::KernelLseek(fd, 0, 1) == end + 512,
        "directory enumeration rejects a position beyond EOF");
  Check(FileSystem::KernelRead(
            fd, block.data(),
            static_cast<size_t>(std::numeric_limits<int>::max()) + 1) ==
                Libs::LibKernel::KERNEL_ERROR_EINVAL &&
            FileSystem::KernelLseek(fd, 0, 1) == end + 512,
        "oversized read fails without changing the directory position");
  Check(FileSystem::KernelClose(fd) == OK, "close directory stream");
  Check(FileSystem::KernelLseek(fd, 0, 0) ==
            Libs::LibKernel::KERNEL_ERROR_EBADF,
        "seek rejects a closed descriptor");
  FileSystem::Umount("/app0");
}

void CheckAmprOrdering(Loader::SymbolDatabase &symbols, uint32_t file_id) {
  Libs::LibAmpr::InitAmpr_1(&symbols);
  const auto find = [&](const char *nid) {
    const auto *symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "AMPR command and submission exports resolve");
    return symbol->vaddr;
  };
  using GetFileStat = int (KYTY_SYSV_ABI *)(uint32_t, FileSystem::FileStat *);
  FileSystem::FileStat stat {};
  Check(reinterpret_cast<GetFileStat>(find("ApkYaHb8Sek"))(file_id, &stat) == OK &&
            (stat.st_mode & 0170000u) == 0100000u && stat.st_size == 3 && stat.st_blocks == 1 &&
            HasTestWriteTime(stat),
        "APR file stat reports a regular file with its size and host times");
  using Unary = void (KYTY_SYSV_ABI *)(void *);
  using AprConstructor = void (KYTY_SYSV_ABI *)(void *, void *, void *);
  using SetBuffer = int (KYTY_SYSV_ABI *)(void *, void *, uint32_t);
  using Offset = uint64_t (KYTY_SYSV_ABI *)(void *);
  using WaitAddress = int (KYTY_SYSV_ABI *)(void *, volatile uint64_t *, uint64_t,
                                          uint8_t, uint8_t);
  using WaitCounter = int (KYTY_SYSV_ABI *)(void *, uint8_t, uint8_t, uint64_t,
                                          uint8_t, uint8_t, uint64_t, uint8_t);
  using WriteCounter = int (KYTY_SYSV_ABI *)(void *, uint8_t, uint8_t, uint64_t,
                                           uint8_t, uint32_t);
  using WriteCounterOnCompletion = int (KYTY_SYSV_ABI *)(void *, uint8_t, uint32_t);
  using MeasureWaitCounter = int (KYTY_SYSV_ABI *)(uint8_t, uint8_t, uint64_t, uint8_t,
                                                  uint8_t, uint64_t, uint8_t);
  using MeasureWriteCounter = int (KYTY_SYSV_ABI *)(uint8_t, uint8_t, uint64_t, uint8_t, uint32_t);
  using MeasureWriteCounterOnCompletion = int (KYTY_SYSV_ABI *)(uint8_t, uint32_t);
  using WriteAddress = int (KYTY_SYSV_ABI *)(void *, volatile uint64_t *, uint64_t);
  using WriteImmediately = int (KYTY_SYSV_ABI *)(void *, volatile uint64_t *, uint64_t,
                                               uint32_t);
  using MeasureWaitAddress = int (KYTY_SYSV_ABI *)(volatile uint64_t *, uint64_t, uint8_t, uint8_t);
  using MeasureWriteAddress = uint64_t (KYTY_SYSV_ABI *)(volatile uint64_t *, uint64_t);
  using MeasureWriteImmediately = uint64_t (KYTY_SYSV_ABI *)(volatile uint64_t *, uint64_t,
                                                           uint32_t);
  using ReadFile = int (KYTY_SYSV_ABI *)(void *, uint64_t, uint64_t, uint32_t,
                                       void *, uint64_t, uint64_t);
  using WriteKernelEvent = int (KYTY_SYSV_ABI *)(void *, uint64_t, uint64_t, uint64_t,
                                               uint64_t, uint64_t);
  struct Result { int32_t result; uint32_t error_offset; };
  using SubmitApr = int (KYTY_SYSV_ABI *)(void *, uint32_t, Result *, uint32_t *);
  using SubmitAmm = int (KYTY_SYSV_ABI *)(void *, uint32_t, uint32_t, uint32_t *);
  using WaitSubmission = int (KYTY_SYSV_ABI *)(uint32_t);
  const auto construct = reinterpret_cast<Unary>(find("8aI7R7WaOlc"));
  const auto construct_apr = reinterpret_cast<AprConstructor>(find("a8uLzYY--tM"));
  const auto construct_amm = reinterpret_cast<Unary>(find("EDq5bqCqYpA"));
  const auto destroy = reinterpret_cast<Unary>(find("GuchCTefuZw"));
  const auto set_buffer = reinterpret_cast<SetBuffer>(find("N-FSPA4S3nI"));
  const auto offset = reinterpret_cast<Offset>(find("GnxKOHEawhk"));
  const auto wait_address = reinterpret_cast<WaitAddress>(find("DLfoNxTFNVk"));
  const auto measure_wait_address = reinterpret_cast<MeasureWaitAddress>(find("0BMj1hgG+kE"));
  const auto measure_wait_address_alias = reinterpret_cast<MeasureWaitAddress>(find("jIlc4p5dSD0"));
  const auto wait_counter = reinterpret_cast<WaitCounter>(find("cQb8Zr8Q0Y0"));
  const auto write_counter = reinterpret_cast<WriteCounter>(find("jK+yuYCI7MA"));
  const auto write_counter_on_completion =
      reinterpret_cast<WriteCounterOnCompletion>(find("3wn42MWTzTs"));
  const auto measure_wait_counter = reinterpret_cast<MeasureWaitCounter>(find("ClnsFLLLcss"));
  const auto measure_write_counter = reinterpret_cast<MeasureWriteCounter>(find("I-Qm+MEso5c"));
  const auto measure_counter_on_completion =
      reinterpret_cast<MeasureWriteCounterOnCompletion>(find("4muPEJ-x5N8"));
  const auto write_address = reinterpret_cast<WriteAddress>(find("sJXyWHjP-F8"));
  const auto write_immediately = reinterpret_cast<WriteImmediately>(find("j0+3uJMxYJY"));
  const auto measure_write_address = reinterpret_cast<MeasureWriteAddress>(find("C+IEj+BsAFM"));
  const auto measure_write_immediately = reinterpret_cast<MeasureWriteImmediately>(find("4fgtGfXDrFc"));
  const auto read_file = reinterpret_cast<ReadFile>(find("mQ16-QdKv7k"));
  const auto write_event = reinterpret_cast<WriteKernelEvent>(find("H896Pt-yB4I"));
  const auto submit_apr = reinterpret_cast<SubmitApr>(find("ASoW5WE-UPo"));
  const auto submit_amm = reinterpret_cast<SubmitAmm>(find("NnKhlMJtIsI"));
  const auto wait_apr = reinterpret_cast<WaitSubmission>(find("rqwFKI4PAiM"));
  const auto wait_amm = reinterpret_cast<WaitSubmission>(find("HXymib4T8gc"));
  struct Buffer {
    std::array<uint64_t, 5> header {};
    std::array<uint32_t, 256> data {};
  };
  std::array<Buffer, 4> buffers;
  const auto reset = [&](size_t apr_count, uint32_t data_size = sizeof(Buffer::data)) {
    for (size_t i = 0; i < buffers.size(); ++i) {
      auto &buffer = buffers[i];
      construct(buffer.header.data());
      if (i < apr_count) {
        construct_apr(buffer.header.data(), &buffer.header[3], &buffer.header[4]);
      } else {
        construct_amm(buffer.header.data());
      }
      Check(set_buffer(buffer.header.data(), buffer.data.data(), data_size) == OK,
            "initialize AMPR command buffer");
    }
  };
  struct LiteralWrite { uint64_t value; uint32_t size; };
  constexpr std::array literal_writes {
      LiteralWrite{0, 8}, LiteralWrite{3, 8}, LiteralWrite{4, 12},
      LiteralWrite{(uint64_t{1} << 34) - 1, 12},
      LiteralWrite{uint64_t{1} << 34, 16}, LiteralWrite{UINT64_MAX, 16}};
  for (const auto &literal : literal_writes) {
    for (const bool immediately : std::array{false, true}) {
      reset(1, literal.size);
      auto *command_buffer = buffers[0].header.data();
      uint64_t fence = ~literal.value;
      const auto append = [&](uint64_t value) {
        return immediately ? write_immediately(command_buffer, &fence, value, 1)
                           : write_address(command_buffer, &fence, value);
      };
      Check(measure_write_address(&fence, literal.value) == literal.size &&
                measure_write_immediately(&fence, literal.value, 1) == literal.size &&
                append(literal.value) == OK && offset(command_buffer) == literal.size,
            "literal write fits exactly its measured command size");
      Check(append(~literal.value) == Libs::LibKernel::KERNEL_ERROR_EBUSY &&
                offset(command_buffer) == literal.size,
            "rejected write preserves the full command buffer offset");
      Result result {1234, 5678};
      uint32_t submission = 0;
      Check(submit_apr(command_buffer, 3, &result, &submission) == OK &&
                wait_apr(submission) == OK && result.result == OK &&
                fence == literal.value,
            "bounded write preserves all sixty-four literal bits");
    }
  }
  struct LiteralWait { uint64_t value; int size; };
  for (const auto &literal : {LiteralWait{0, 8}, LiteralWait{1, 12}, LiteralWait{UINT32_MAX, 12},
                              LiteralWait{uint64_t{1} << 32, 16}}) {
    reset(1, literal.size);
    auto *command_buffer = buffers[0].header.data();
    uint64_t fence = 0;
    Check(measure_wait_address(&fence, literal.value, 6, 1) == literal.size &&
              measure_wait_address_alias(&fence, literal.value, 0, 0) == literal.size &&
              wait_address(command_buffer, &fence, literal.value, 0, 0) == OK &&
              offset(command_buffer) == literal.size,
          "wait on address fits exactly its measured command size");
    constexpr auto Invalid = Libs::LibKernel::KERNEL_ERROR_EINVAL;
    auto *misaligned = reinterpret_cast<uint64_t *>(reinterpret_cast<char *>(&fence) + 4);
    Check(measure_wait_address(misaligned, literal.value, 0, 0) == Invalid &&
              measure_wait_address(&fence, literal.value, 7, 0) == Invalid &&
              measure_wait_address(&fence, literal.value, 0, 2) == Invalid &&
              wait_address(command_buffer, &fence, literal.value, 0, 2) == Invalid,
          "wait on address rejects a misaligned address, comparison or flush");
  }
  reset(1, 24);
  auto *short_batch = buffers[0].header.data();
  std::array<char, 3> read_output {};
  const auto append_read = [&]() {
    return read_file(short_batch, reinterpret_cast<uint64_t>(&short_batch[3]),
                     reinterpret_cast<uint64_t>(&short_batch[4]), file_id,
                     read_output.data(), read_output.size(), 0);
  };
  Check(append_read() == OK && offset(short_batch) == 20 &&
            append_read() == Libs::LibKernel::KERNEL_ERROR_EBUSY &&
            offset(short_batch) == 20,
        "APR reports a full batch so the caller can retry the pending read");
  reset(1, 768);
  std::array<std::array<char, 3>, 16> batch_output {};
  std::array<uint64_t, 16> batch_fences {};
  auto *batch = buffers[0].header.data();
  for (size_t i = 0; i < batch_fences.size(); ++i) {
    Check(read_file(batch, reinterpret_cast<uint64_t>(&buffers[0].header[3]),
                    reinterpret_cast<uint64_t>(&buffers[0].header[4]), file_id,
                    batch_output[i].data(), batch_output[i].size(), 0) == OK &&
              write_address(batch, &batch_fences[i], i + 1) == OK,
          "sixteen APR read/fence pairs fit the guest's 768-byte command buffer");
  }
  Result batch_result {1234, 5678};
  uint32_t batch_submission = 0;
  Check(submit_apr(batch, 3, &batch_result, &batch_submission) == OK &&
            wait_apr(batch_submission) == OK && batch_result.result == OK,
        "complete the bounded APR read batch");
  for (size_t i = 0; i < batch_fences.size(); ++i) {
    Check(batch_fences[i] == i + 1 &&
              std::memcmp(batch_output[i].data(), "APR", 3) == 0,
          "every read publishes its data and completion, including requests fourteen and fifteen");
  }
  // WaitCompare order: ==, unsigned >/<, !=, wrapped >=, signed >/<.
  struct Comparison { uint8_t compare; uint64_t blocked, reference, released; };
  constexpr std::array comparisons {
      Comparison{0, 1, 2, 2}, Comparison{1, 0x40000000000019c3, 0x40000000000019c3,
                                   0x40000000000019c4},
      Comparison{1, 0, INT64_MAX, uint64_t{1} << 63},
      Comparison{2, UINT64_MAX, uint64_t{1} << 63, INT64_MAX}, Comparison{3, 2, 2, 3},
      Comparison{4, UINT64_MAX - 1, UINT64_MAX, 0},
      Comparison{5, UINT64_MAX, 0, 1}, Comparison{6, 0, 0, UINT64_MAX}};
  for (const auto &comparison : comparisons) {
    reset(3);
    uint64_t fence = comparison.blocked;
    uint64_t blocked_done = 0, read_done = 0, lower_done = 0;
    std::array<char, 3> output {};
    std::array<Result, 3> results {{{1234, 5678}, {1234, 5678}, {1234, 5678}}};
    std::array<uint32_t, 4> ids {};
    auto *blocked = buffers[0].header.data();
    auto *reader = buffers[1].header.data();
    auto *lower = buffers[2].header.data();
    auto *producer = buffers[3].header.data();
    Check(wait_address(blocked, &fence, comparison.reference, comparison.compare, 0) == OK &&
              write_address(blocked, &blocked_done, 1) == OK &&
              read_file(reader, reinterpret_cast<uint64_t>(&buffers[1].header[3]),
                        reinterpret_cast<uint64_t>(&buffers[1].header[4]), file_id,
                        output.data(), output.size(), 0) == OK &&
              write_address(reader, &read_done, 2) == OK &&
              write_address(lower, &lower_done, 3) == OK &&
              write_address(producer, &fence, comparison.released) == OK,
          "build dependent APR read and later AMM fence producer");
    Check(submit_apr(blocked, 3, &results[0], &ids[0]) == OK &&
              submit_apr(reader, 3, &results[1], &ids[1]) == OK &&
              submit_apr(lower, 4, &results[2], &ids[2]) == OK && wait_apr(ids[2]) == OK,
          "APR submit returns while blocked and a lower priority completes");
    Check(lower_done == 3 && blocked_done == 0 && read_done == 0 &&
              output == std::array<char, 3>{} && results[0].result == 1234 &&
              results[1].result == 1234,
          "unsatisfied wait blocks later buffers at its priority without publishing completion");
    Check(submit_amm(buffers[3].data.data(), static_cast<uint32_t>(offset(producer)), 1,
                     &ids[3]) == OK && wait_amm(ids[3]) == OK &&
              wait_apr(ids[0]) == OK && wait_apr(ids[1]) == OK,
          "later AMM submission releases the APR dependency");
    Check(blocked_done == 1 && read_done == 2 && std::memcmp(output.data(), "APR", 3) == 0,
          "APR reads real file bytes only after its dependency completes");
    for (const auto &result : results) {
      Check(result.result == OK,
            "submission wait observes the completed result");
    }
  }
  constexpr std::array counter_words {0x07ff2002u, 0x07002102u, 0x00000001u,
                                      0x07fff006u, 0x07000106u, 0x00000001u};
  reset(1, sizeof(counter_words));
  auto &counter_buffer = buffers[0];
  auto *counter_header = counter_buffer.header.data();
  const auto check_counter_size = [&](auto write, auto measure, auto... args) {
    const auto start = offset(counter_header);
    Check(write(counter_header, args...) == OK &&
              static_cast<int>(offset(counter_header) - start) == measure(args...),
          "counter record occupies its measured byte count");
  };
  check_counter_size(wait_counter, measure_wait_counter, 7, 1, 0xff, 1, 0, 0, 0);
  check_counter_size(wait_counter, measure_wait_counter, 7, 1, 0x100, 1, 0, 0, 0);
  check_counter_size(write_counter, measure_write_counter, 7, 1, 0xfff, 0, 0);
  check_counter_size(write_counter_on_completion, measure_counter_on_completion, 7, 0x1000);
  Check(offset(counter_header) == sizeof(counter_words) &&
            std::equal(counter_words.begin(), counter_words.end(), counter_buffer.data.begin()),
        "counter commands fill the buffer with their compact and extended records");
  const auto full = counter_buffer;
  Check(wait_counter(counter_header, 7, 1, 0xff, 1, 0, 0, 0) == Libs::LibKernel::KERNEL_ERROR_EBUSY &&
            write_counter(counter_header, 7, 1, 0xfff, 0, 0) == Libs::LibKernel::KERNEL_ERROR_EBUSY &&
            counter_buffer.header == full.header && counter_buffer.data == full.data,
        "full counter command buffer preserves its header and data on overflow");
  counter_header[0] |= 0x20000u; // APR map active
  Check(write_counter_on_completion(counter_header, 7, 1) == Libs::LibKernel::KERNEL_ERROR_EPERM &&
            offset(counter_header) == sizeof(counter_words),
        "counter write rejected inside an APR map");
  constexpr uint64_t wide = uint64_t{1} << 32;
  constexpr int invalid_counter = Libs::LibKernel::KERNEL_ERROR_EINVAL;
  Check(measure_wait_counter(7, 0, 0, 1, 1, 0xffff, 0) == 8 &&
            measure_wait_counter(7, 0, 0, 1, 1, 0x10000, 0) == 12 &&
            measure_wait_counter(7, 0, wide, 1, 1, wide, 0) == 20 &&
            measure_wait_counter(7, 0, wide, 1, 0, 0, 0) == 12 &&
            measure_write_counter(7, 0, wide, 0, 0) == 12 &&
            measure_counter_on_completion(7, 0xfff) == 4,
        "counter measurements account for wide operands, masks and immediate boundaries");
  Check(measure_wait_counter(7, 1, 0, 7, 0, 0, 0) == invalid_counter &&
            measure_write_counter(7, 1, 0, 5, 0) == invalid_counter &&
            measure_counter_on_completion(128, 0) == invalid_counter,
        "counter measurements return the signed error for invalid parameters");
  constexpr std::array counter_comparisons {
      Comparison{1, 0, 0, 1}, Comparison{1, 0, 0, 1},
      Comparison{4, 0x7ffffffe, 0x7fffffff, 0x80000000},
      Comparison{5, 0xffffffff, 0, 1}};
  for (const auto &comparison : counter_comparisons) {
    reset(1);
    auto *producer = buffers[0].header.data();
    auto *consumer = buffers[1].header.data();
    auto *lower = buffers[2].header.data();
    constexpr uint8_t Counter = 127;
    constexpr auto Invalid = Libs::LibKernel::KERNEL_ERROR_EINVAL;
    Check(write_counter(producer, 128, 1, 1, 0, 0) == Invalid &&
              write_counter(producer, Counter, 8, 1, 0, 0) == Invalid &&
              write_counter(producer, Counter, 1, 1, 5, 0) == Invalid &&
              write_counter(producer, Counter, 1, 1, 0, 2) == Invalid &&
              wait_counter(consumer, Counter, 8, 0, 1, 0, 0, 0) == Invalid &&
              wait_counter(consumer, Counter, 1, 0, 7, 0, 0, 0) == Invalid &&
              wait_counter(consumer, Counter, 1, 0, 1, 2, 0, 0) == Invalid &&
              wait_counter(consumer, Counter, 1, 0, 1, 0, 0, 2) == Invalid &&
              offset(producer) == 0 && offset(consumer) == 0,
          "invalid counter operations fail without appending a command");
    uint64_t retired = 0, lower_done = 0;
    std::array<char, 3> output {};
    Result result {1234, 5678};
    std::array<uint32_t, 4> ids {};
    if (comparison.blocked != 0) {
      auto *initializer = buffers[3].header.data();
      Check(write_counter(initializer, Counter, 1, comparison.blocked, 0, 0) == OK &&
                submit_amm(buffers[3].data.data(), static_cast<uint32_t>(offset(initializer)),
                           0, &ids[3]) == OK && wait_amm(ids[3]) == OK,
            "initialize shared counter before dependent submissions");
    }
    Check(read_file(producer, reinterpret_cast<uint64_t>(&buffers[0].header[3]),
                    reinterpret_cast<uint64_t>(&buffers[0].header[4]), file_id,
                    output.data(), output.size(), 0) == OK &&
              write_counter(producer, Counter, 1, comparison.released, 0, 0) == OK &&
              wait_counter(consumer, Counter, 1, comparison.reference, comparison.compare,
                           0, 0, 0) == OK &&
              write_counter(consumer, Counter, 1, 0, 0, 0) == OK &&
              write_address(consumer, &retired, 1) == OK &&
              write_address(lower, &lower_done, 1) == OK,
          "build APR completion and dependent AMM counter reset");
    Check(submit_amm(buffers[1].data.data(), static_cast<uint32_t>(offset(consumer)),
                     0, &ids[1]) == OK &&
              submit_amm(buffers[2].data.data(), static_cast<uint32_t>(offset(lower)),
                         1, &ids[2]) == OK && wait_amm(ids[2]) == OK &&
              lower_done == 1 && retired == 0,
          "counter wait blocks AMM retirement while its lower priority progresses");
    Check(submit_apr(producer, 3, &result, &ids[0]) == OK && wait_amm(ids[1]) == OK &&
              wait_apr(ids[0]) == OK && result.result == OK && retired == 1 &&
              std::memcmp(output.data(), "APR", 3) == 0,
          "shared counter completion releases AMM only after APR read and resets for reuse");
  }
  reset(1);
  namespace EventQueue = Libs::LibKernel::EventQueue;
  EventQueue::KernelEqueue queue = EventQueue::KERNEL_EQUEUE_INVALID;
  uint64_t ampr_user_data = 1, user_data = 2;
  Check(EventQueue::KernelCreateEqueue(&queue, "apr-completion") == OK &&
            EventQueue::KernelAddAmprEvent(queue, 42, &ampr_user_data) == OK &&
            EventQueue::KernelAddUserEventEdge(queue, 42) == OK,
        "AMPR and user events can share an identifier");
  std::array<char, 3> output {};
  Result event_result {1234, 5678};
  uint32_t event_submission = 0;
  auto *reader = buffers[0].header.data();
  Check(read_file(reader, reinterpret_cast<uint64_t>(&buffers[0].header[3]),
                  reinterpret_cast<uint64_t>(&buffers[0].header[4]), file_id,
                  output.data(), output.size(), 0) == OK &&
            write_event(reader, queue, 42, 0x123456789abc, 0, 0) == OK &&
            submit_apr(reader, 3, &event_result, &event_submission) == OK &&
            wait_apr(event_submission) == OK && event_result.result == OK,
        "APR read submits its completion event");
  std::array<EventQueue::KernelEvent, 2> events {};
  int event_count = 0;
  const Libs::LibKernel::KernelUseconds poll = 0;
  Check(EventQueue::KernelWaitEqueue(queue, events.data(), 2, &event_count, &poll) == OK &&
            event_count == 1 && events[0].ident == 42 && events[0].filter == -25 &&
            events[0].data == 0x123456789abc && events[0].udata == &ampr_user_data &&
            std::memcmp(output.data(), "APR", 3) == 0,
        "APR completion reports the AMPR filter, payload and registration user data");
  Check(EventQueue::KernelDeleteAmprEvent(queue, 42) == OK &&
            EventQueue::KernelTriggerEvent(queue, 42, -25, nullptr) ==
                Libs::LibKernel::KERNEL_ERROR_ENOENT &&
            EventQueue::KernelTriggerUserEvent(queue, 42, &user_data) == OK &&
            EventQueue::KernelWaitEqueue(queue, events.data(), 2, &event_count, &poll) == OK &&
            event_count == 1 && events[0].filter == EventQueue::KERNEL_EVFILT_USER &&
            events[0].udata == &user_data,
        "deleting AMPR leaves the user event with the same identifier intact");
  Check(EventQueue::KernelDeleteEqueue(queue) == OK, "delete APR completion queue");
  reset(0);
  uint64_t cpu_fence = 0, amm_done = 0, lower_done = 0;
  std::array<uint32_t, 2> ids {};
  Check(wait_address(buffers[0].header.data(), &cpu_fence, 0, 1, 0) == OK &&
            write_address(buffers[0].header.data(), &amm_done, 1) == OK &&
            write_address(buffers[1].header.data(), &lower_done, 1) == OK &&
            submit_amm(buffers[0].data.data(), static_cast<uint32_t>(offset(buffers[0].header.data())),
                       0, &ids[0]) == OK &&
            submit_amm(buffers[1].data.data(), static_cast<uint32_t>(offset(buffers[1].header.data())),
                       1, &ids[1]) == OK && wait_amm(ids[1]) == OK,
        "AMM lower priority progresses while its high priority waits");
  Check(lower_done == 1 && amm_done == 0, "AMM wait preserves its dependency");
  std::atomic_ref(cpu_fence).store(1, std::memory_order_release);
  Check(wait_amm(ids[0]) == OK && amm_done == 1,
        "AMM observes an external CPU fence store without a submission notification");
  for (auto &buffer : buffers) {
    destroy(buffer.header.data());
  }
}

void CheckAprPaths(const std::filesystem::path &root) {
  Loader::SymbolDatabase symbols;
  Libs::LibKernelApr::InitLibKernel_1_Apr(&symbols);
  const auto *resolve_symbol = symbols.FindByNid("w5fcCG+t31g", Loader::SymbolType::Func);
  const auto *each_symbol = symbols.FindByNid("C+Khtbbx2g8", Loader::SymbolType::Func);
  Check(resolve_symbol && each_symbol, "APR path exports are registered");
  using Resolve = int (KYTY_SYSV_ABI *)(const char *, const char *const *, uint32_t,
                                      uint32_t *, uint64_t *, uint32_t *);
  using ResolveEach = int (KYTY_SYSV_ABI *)(const char *, const char *const *, uint32_t,
                                          uint32_t *, uint64_t *, int *);
  const auto resolve = reinterpret_cast<Resolve>(resolve_symbol->vaddr);
  const auto resolve_each = reinterpret_cast<ResolveEach>(each_symbol->vaddr);
  Common::File fixture;
  Check(fixture.Create(root / "apr.dat"), "create APR fixture");
  fixture.Write("APR", 3);
  fixture.Close();
  FileSystem::Mount(root, "/app0");

  uint32_t expected_id = 0xffffffffu;
  for (const auto &parts : {std::array{"", "/app0/apr.dat"},
                           std::array{"/app0/", "apr.dat"},
                           std::array{"/", "app0/apr.dat"},
                           std::array{"/app", "0/apr.dat"}}) {
    uint32_t id = 0xffffffffu, error_index = 0xffffffffu;
    uint64_t size = 0;
    Check(resolve(parts[0], &parts[1], 1, &id, &size, &error_index) == OK &&
              id != 0xffffffffu && size == 3,
          "APR concatenates empty, one-character and partial-component prefixes");
    if (expected_id == 0xffffffffu) {
      expected_id = id;
    }
    Check(id == expected_id, "equivalent APR paths return the same ID");
  }

  const char *paths[] = {"/app0/missing.dat", "/app0/apr.dat"};
  uint32_t ids[2] = {}, error_index = 0xffffffffu;
  uint64_t sizes[2] = {1, 1};
  int results[2] = {};
  Check(resolve_each("", paths, 2, ids, sizes, results) == 1 &&
            results[0] == Libs::LibKernel::KERNEL_ERROR_ENOENT && results[1] == OK &&
            ids[0] == 0xffffffffu && ids[1] == expected_id && sizes[0] == 0 && sizes[1] == 3,
        "APR foreach reports a missing path and continues to the valid file");

  // These paths share the old 31-bit FNV-1a ID (0x122d1544).
  const char *collision_paths[] = {"perf-audit/test_00015ddf.bin",
                                   "perf-audit/test_000389b8.bin"};
  Check(std::filesystem::create_directory(root / "perf-audit"), "create APR collision directory");
  for (size_t i = 0; i < 2; ++i) {
    Check(fixture.Create(root / collision_paths[i]), "create APR collision fixture");
    fixture.Write(i == 0 ? "APR" : "OTHER", i == 0 ? 3 : 5);
    fixture.Close();
  }
  uint32_t collision_ids[2] = {};
  Check(resolve("/app0/", collision_paths, 2, collision_ids, sizes, &error_index) == OK &&
            collision_ids[0] != collision_ids[1] && collision_ids[0] != 0xffffffffu &&
            collision_ids[1] != 0xffffffffu && sizes[0] == 3 && sizes[1] == 5,
        "APR assigns distinct valid IDs to colliding paths");
  const auto *stat_symbol = symbols.FindByNid("ApkYaHb8Sek", Loader::SymbolType::Func);
  const auto *size_symbol = symbols.FindByNid("WvEu7yl3Ivg", Loader::SymbolType::Func);
  Check(stat_symbol && size_symbol, "APR file metadata exports are registered");
  using Stat = int (KYTY_SYSV_ABI *)(uint32_t, FileSystem::FileStat *);
  using Size = int (KYTY_SYSV_ABI *)(uint32_t, uint64_t *);
  for (size_t i = 0; i < 2; ++i) {
    FileSystem::FileStat stat {};
    uint64_t size = 0;
    Check(resolve("/app0/", &collision_paths[i], 1, ids, nullptr, &error_index) == OK &&
              ids[0] == collision_ids[i] &&
              reinterpret_cast<Stat>(stat_symbol->vaddr)(ids[0], &stat) == OK &&
              reinterpret_cast<Size>(size_symbol->vaddr)(ids[0], &size) == OK &&
              stat.st_size == static_cast<int64_t>(sizes[i]) && size == sizes[i],
          "APR re-resolution preserves each file's ID, host path and cached size");
  }
  const char *directory_path[] = {"perf-audit"};
  uint64_t directory_size = 0, cached_size = 1;
  Check(resolve("/app0/", directory_path, 1, ids, &directory_size, &error_index) == OK &&
            directory_size == 0x10000 &&
            reinterpret_cast<Size>(size_symbol->vaddr)(ids[0], &cached_size) == OK &&
            cached_size == 0 &&
            reinterpret_cast<Size>(size_symbol->vaddr)(0xfffffffeu, &cached_size) != OK,
        "APR resolves a directory and reports sizes only for known IDs");

  // PATH_MAX includes NUL; all components remain below NAME_MAX (255).
  std::string longest = "/app0/";
  for (int i = 0; i < 3; ++i) {
    longest += std::string(254, 'a') + '/';
  }
  longest += std::string(1023 - longest.size(), 'b');
  paths[0] = longest.c_str();
  Check(resolve("", paths, 1, ids, sizes, &error_index) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_ENOENT && error_index == 0,
        "APR accepts a pathname whose final NUL is at PATH_MAX minus one");
  Check(resolve("/", paths, 1, ids, sizes, &error_index) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_ENAMETOOLONG,
        "APR rejects concatenated paths exceeding PATH_MAX");
  std::array<char, 1024> unterminated;
  unterminated.fill('/');
  paths[0] = unterminated.data();
  Check(resolve("", paths, 1, ids, sizes, &error_index) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_ENAMETOOLONG,
        "APR rejects an unterminated pathname");
  paths[0] = "apr.dat";
  Check(resolve(unterminated.data(), paths, 1, ids, sizes, &error_index) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_ENAMETOOLONG,
        "APR rejects an unterminated prefix");
  SetUnixWriteTime(root / collision_paths[0], 1700000000123456700);
  CheckAmprOrdering(symbols, collision_ids[0]);
  FileSystem::Umount("/app0");
}

std::array<int, 2> CreateTcpPair() {
  namespace Net = Libs::Network::Net;
  // Guest sockaddr_in: length, family, network-order port/address, padding.
  std::array<uint8_t, 16> address {16, 2, 0, 0, 127, 0, 0, 1};
  const int listener = Net::Socket(2, 1, 0);
  Check(listener >= 0, "create loopback listener");
  Check(Net::Bind(listener, address.data(), address.size()) == 0, "bind loopback");
  Check(Net::Listen(listener, 1) == 0, "listen on loopback");
  uint32_t address_size = address.size();
  Check(Net::Getsockname(listener, address.data(), &address_size) == 0,
        "get assigned loopback port");
  const int writer = Net::Socket(2, 1, 0);
  Check(writer >= 0 && Net::Connect(writer, address.data(), address_size) == 0,
        "connect wake socket");
  const int reader = Net::Accept(listener, nullptr, nullptr);
  Check(reader >= 0, "accept wake socket");
  Check(Net::SocketClose(listener) == 0, "close listener");
  return {reader, writer};
}

#if defined(_WIN32)
void CheckSocketReceiveConcurrency() {
  namespace Net = Libs::Network::Net;
  const auto [reader, writer] = CreateTcpPair();
  const int timeout_ms = 3000;
  Check(Net::Setsockopt(reader, 0xffff, 0x1006, &timeout_ms, sizeof(timeout_ms)) == 0,
        "bound the blocked receive concurrency fixture");
  std::promise<void> entered;
  std::promise<int64_t> completed;
  auto entered_future = entered.get_future();
  auto completed_future = completed.get_future();
  std::jthread receiver([&] {
    char byte = 0;
    entered.set_value();
    completed.set_value(Net::Recv(reader, &byte, 1, 0x42));
  });
  Check(entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
        "start blocked reader");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  char byte = 0;
  const auto before_nonblocking = std::chrono::steady_clock::now();
  Check(Net::Recv(reader, &byte, 1, 0x80) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK &&
            std::chrono::steady_clock::now() - before_nonblocking < std::chrono::milliseconds(500) &&
            completed_future.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout,
        "DONTWAIT does not wait behind another blocked reader");
  const auto before_close = std::chrono::steady_clock::now();
  Check(Net::SocketClose(reader) == 0, "close succeeds while another thread receives");
  Check(std::chrono::steady_clock::now() - before_close < std::chrono::seconds(1),
        "close does not wait for the blocked receive timeout");
  Check(completed_future.wait_for(std::chrono::seconds(1)) == std::future_status::ready,
        "close wakes the blocked receive within one second");
  Check(completed_future.get() <= 0, "closed receive reports EOF or error");
  Check(std::chrono::steady_clock::now() - before_close < std::chrono::seconds(1),
        "closing a socket wakes its blocked receive before the receive timeout");
  receiver.join();
  Check(Net::SocketClose(writer) == 0, "close blocked receive writer");

  const auto [shutdown_reader, shutdown_writer] = CreateTcpPair();
  Check(Net::Setsockopt(shutdown_reader, 0xffff, 0x1006, &timeout_ms, sizeof(timeout_ms)) == 0 &&
            Net::Send(shutdown_writer, "x", 1, 0) == 1 &&
            Net::Recv(shutdown_reader, &byte, 1, 0x42) == 1 && byte == 'x' &&
            Net::Shutdown(shutdown_reader, 0) == 0 &&
            Net::Recv(shutdown_reader, &byte, 1, 0) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_ESHUTDOWN,
        "receive shutdown rejects bytes retained by an earlier peek");
  Check(Net::SocketClose(shutdown_reader) == 0 && Net::SocketClose(shutdown_writer) == 0,
        "close receive shutdown fixture");
}

void CheckSocketReceiveBuffer(int reader, int writer) {
  namespace Net = Libs::Network::Net;
  constexpr int PeekWaitAll = 0x42;
  constexpr char Payload[] = "abcdef";
  const int timeout_ms = 2000;
  Check(Net::Setsockopt(reader, 0xffff, 0x1006, &timeout_ms, sizeof(timeout_ms)) == 0,
        "bound blocking receive regressions with SO_RCVTIMEO");
  Check(Net::Send(writer, Payload, 2, 0) == 2, "send first TCP fragment");
  std::jthread sender([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Check(Net::Send(writer, Payload + 2, 4, 0) == 4, "send second TCP fragment");
  });
  std::array<char, 8> received {};
  Check(Net::Recv(reader, received.data(), 6, PeekWaitAll) == 6 &&
            std::memcmp(received.data(), Payload, 6) == 0,
        "combined peek waits for fragmented TCP bytes");
  sender.join();
  received.fill(0);
  Check(Net::Recv(reader, received.data(), 6, PeekWaitAll) == 6 &&
            std::memcmp(received.data(), Payload, 6) == 0,
        "repeated combined peek preserves all bytes");

  const int epoll = Net::EpollCreate("buffered receive", 0);
  Net::NetEpollEvent registration {};
  registration.events = 1;
  registration.data.u64 = 0x12345678;
  Check(epoll >= 0 && Net::EpollControl(epoll, 1, reader, &registration) == 0,
        "register buffered socket readability");
  const auto check_readable = [&](bool expected) {
    std::array<uint64_t, 16> readable {};
    const auto bit = uint64_t {1} << (reader % 64);
    readable[reader / 64] = bit;
    const std::array<int64_t, 2> timeout {expected ? 1 : 0, 0};
    Check(Net::Select(reader + 1, readable.data(), nullptr, nullptr, timeout.data()) ==
              (expected ? 1 : 0) && readable[reader / 64] == (expected ? bit : 0),
          "select reflects buffered bytes and their removal");
    if (expected) {
      auto writable = readable;
      Check(Net::Select(reader + 1, readable.data(), writable.data(), nullptr,
                        timeout.data()) == 2 && readable[reader / 64] == bit &&
                writable[reader / 64] == bit,
            "select counts readable and writable bits once each");
    }
    Net::NetEpollEvent event {};
    Check(Net::EpollWait(epoll, &event, 1, expected ? 1000000 : 0) ==
              (expected ? 1 : 0) &&
              (!expected || (event.events == 1 && event.data.u64 == registration.data.u64)),
          "epoll reflects buffered bytes and preserves registration data");
  };
  check_readable(true);
  std::array<uint8_t, 16> peer {}, expected_peer {};
  uint32_t peer_size = peer.size(), expected_peer_size = expected_peer.size();
  Check(Net::Getsockname(writer, expected_peer.data(), &expected_peer_size) == 0 &&
            Net::Recv(reader, received.data(), 0, PeekWaitAll) == 0 &&
            Net::Recvfrom(reader, received.data(), 2, 0, peer.data(), &peer_size) == 2 &&
            peer_size == expected_peer_size && peer == expected_peer &&
            std::memcmp(received.data(), Payload, 2) == 0 &&
            FileSystem::KernelRead(reader, received.data(), 2) == 2 &&
            std::memcmp(received.data(), Payload + 2, 2) == 0,
        "zero-length peek preserves bytes; recvfrom returns peer and shares kernel read buffer");
  check_readable(true);
  Check(Net::Send(writer, "gh", 2, 0) == 2 &&
            Net::Recv(reader, received.data(), 4, 0x40) == 4 &&
            std::memcmp(received.data(), "efgh", 4) == 0,
        "waitall joins buffered bytes with newly received bytes");
  check_readable(false);
  Check(Net::Send(writer, "mn", 2, 0) == 2, "send plain peek fixture");
  const auto before_peek = std::chrono::steady_clock::now();
  Check(Net::Recv(reader, received.data(), 4, 2) == 2 &&
            std::memcmp(received.data(), "mn", 2) == 0 &&
            std::chrono::steady_clock::now() - before_peek < std::chrono::milliseconds(500) &&
            Net::Recv(reader, received.data(), 4, 0) == 2 &&
            std::memcmp(received.data(), "mn", 2) == 0,
        "plain peek returns available bytes promptly and preserves them for ordinary receive");

  const int enabled = 1, disabled = 0;
  Check(Net::Setsockopt(reader, 0xffff, 0x1200, &enabled, sizeof(enabled)) == 0 &&
            Net::Recv(reader, received.data(), 4, PeekWaitAll) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK,
        "empty nonblocking combined peek returns would-block");
  Check(Net::Send(writer, "ij", 2, 0) == 2, "send nonblocking receive fixture");
  check_readable(true);
  *Libs::Posix::GetErrorAddr() = Libs::Posix::POSIX_EINVAL;
  for (int i = 0; i < 2; ++i) {
    Check(Net::Recv(reader, received.data(), 4, PeekWaitAll) == 2 &&
              std::memcmp(received.data(), "ij", 2) == 0 &&
              *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EINVAL,
          "nonblocking combined peek preserves a short result and successful errno");
  }
  Check(Net::Recv(reader, received.data(), 4, 0) == 2 &&
            std::memcmp(received.data(), "ij", 2) == 0,
        "ordinary receive consumes a short buffered result");
  check_readable(false);
  Check(Net::Setsockopt(reader, 0xffff, 0x1200, &disabled, sizeof(disabled)) == 0 &&
            Net::EpollDestroy(epoll) == 0,
        "restore blocking receives and destroy epoll");
  Check(Net::Recv(reader, received.data(), 4, PeekWaitAll | 0x80) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK,
        "per-call nonblocking combined peek returns would-block on a blocking socket");
  Check(Net::Send(writer, "kl", 2, 0) == 2 && Net::Shutdown(writer, 1) == 0,
        "send a final partial payload and EOF");
  for (int i = 0; i < 2; ++i) {
    Check(Net::Recv(reader, received.data(), 4, PeekWaitAll) == 2 &&
              std::memcmp(received.data(), "kl", 2) == 0,
          "EOF ends waitall while repeated peeks preserve the short payload");
  }
  Check(Net::Recv(reader, received.data(), 4, 0x40) == 2 &&
            std::memcmp(received.data(), "kl", 2) == 0 &&
            Net::Recv(reader, received.data(), 4, PeekWaitAll) == 0,
        "draining the final buffered payload exposes EOF");

  const int datagram = Net::Socket(2, 2, 0);
  const int datagram_writer = Net::Socket(2, 2, 0);
  std::array<uint8_t, 16> address {16, 2, 0, 0, 127, 0, 0, 1};
  uint32_t address_size = address.size();
  Check(datagram >= 0 && datagram_writer >= 0 &&
            Net::Bind(datagram, address.data(), address.size()) == 0 &&
            Net::Getsockname(datagram, address.data(), &address_size) == 0 &&
            Net::Setsockopt(datagram, 0xffff, 0x1006, &timeout_ms, sizeof(timeout_ms)) == 0 &&
            Net::Sendto(datagram_writer, Payload, 6, 0, address.data(), address_size) == 6,
        "create bounded UDP truncation fixture");
  *Libs::Posix::GetErrorAddr() = Libs::Posix::POSIX_EINVAL;
  Check(Net::Recvfrom(datagram, received.data(), 2, 0, nullptr, nullptr) == 2 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EINVAL &&
            std::memcmp(received.data(), Payload, 2) == 0 &&
            Net::Setsockopt(datagram, 0xffff, 0x1200, &enabled, sizeof(enabled)) == 0 &&
            Net::Recv(datagram, received.data(), received.size(), 0) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK,
        "UDP truncation returns its prefix and discards the rest of the datagram");
  Check(Net::SocketClose(datagram) == 0 && Net::SocketClose(datagram_writer) == 0,
        "close UDP truncation fixture");
}
#endif

#if defined(__linux__)
void KYTY_SYSV_ABI RecordNetCtlEvent(int event, void* arg) {
  auto& events = *static_cast<std::array<int, 2>*>(arg);
  ++events[0];
  events[1] = event;
}

void TestNetCtlHostIpv4() {
  using namespace Libs::Network::NetCtl;
  ifaddrs* interfaces = nullptr;
  Check(getifaddrs(&interfaces) == 0, "enumerate host IPv4 addresses");
  std::vector<uint32_t> host_addresses;
  for (auto* interface = interfaces; interface != nullptr; interface = interface->ifa_next) {
    if (interface->ifa_addr == nullptr || interface->ifa_addr->sa_family != AF_INET ||
        (interface->ifa_flags & IFF_UP) == 0 || (interface->ifa_flags & IFF_RUNNING) == 0 ||
        (interface->ifa_flags & IFF_LOOPBACK) != 0) {
      continue;
    }
    const auto address = reinterpret_cast<const sockaddr_in*>(interface->ifa_addr)->sin_addr;
    if (address.s_addr != 0 && (ntohl(address.s_addr) >> 24) != 127) {
      host_addresses.push_back(address.s_addr);
    }
  }
  freeifaddrs(interfaces);

  Config::ConfigOptions options;
  options.printf_direction = Config::LogDirection::Silent;
  Check(!options.network_connected, "host networking requires explicit opt-in");
  alignas(uint32_t) std::array<char, 256> storage {};
  auto* info = reinterpret_cast<NetCtlInfo*>(storage.data());
  constexpr int NotConnected = static_cast<int>(0x80412108u);
  Check(NetCtlGetInfo(14, nullptr) == static_cast<int>(0x80412107u) &&
            NetCtlGetInfo(0, info) == static_cast<int>(0x80412106u) &&
            NetCtlGetInfo(22, info) == static_cast<int>(0x80412106u),
        "NetCtl reports invalid output addresses and information codes");
  for (bool enabled : {false, true}) {
    options.network_connected = enabled;
    Config::Load(options);
    Check(NetCtlInit() == OK, "initialize NetCtl for selected network mode");
    const bool connected = enabled && !host_addresses.empty();
    int state = -1;
    Check(NetCtlGetState(&state) == OK && state == (connected ? 3 : 0),
          "NetCtl IPv4 state matches opt-in and host connectivity");
    Check(NetCtlGetStateV6(&state) == OK && state == 0,
          "IPv4 connectivity does not advertise IPv6 support");

    Check(NetCtlGetInfo(14, info) == (connected ? OK : NotConnected),
          "NetCtl IPv4 query respects network mode and host state");
    in_addr address {};
    if (connected) {
      Check(inet_pton(AF_INET, storage.data(), &address) == 1 &&
                std::find(host_addresses.begin(), host_addresses.end(), address.s_addr) !=
                    host_addresses.end(),
            "NetCtl reports an IPv4 address assigned to an active host interface");
    }
    Check(NetCtlGetInfo(15, info) == (connected ? OK : NotConnected) &&
              (!connected || inet_pton(AF_INET, storage.data(), &address) == 1),
          "NetCtl returns the active IPv4 netmask only in connected mode");
    const int gateway_result = NetCtlGetInfo(16, info);
    Check(gateway_result == NotConnected ||
              (connected && gateway_result == OK &&
               inet_pton(AF_INET, storage.data(), &address) == 1),
          "NetCtl reports a valid IPv4 gateway or its absence");

    std::array<int, 2> events {};
    int callback_id = -1;
    Check(NetCtlRegisterCallback(RecordNetCtlEvent, &events, &callback_id) == OK &&
              NetCtlCheckCallback() == OK && events[0] == 1 &&
              events[1] == (connected ? 3 : 1) && NetCtlCheckCallback() == OK && events[0] == 1,
          "NetCtl delivers the matching connection event once while state is unchanged");
    Check(NetCtlUnregisterCallback(callback_id) == OK, "release NetCtl callback");
    NetCtlTerm();
  }
  options.network_connected = false;
  Config::Load(options);
}
#endif

template <int Mode>
void KYTY_SYSV_ABI RecordNpState(int user_id, uint32_t state, void* arg) {
  auto& event = *static_cast<std::array<int, 3>*>(arg);
  ++event[0];
  event[1] = user_id;
  event[2] = static_cast<int>(state);
}

void TestNpEmulation() {
  using namespace Libs::Network::NpManager;
  using namespace Libs::Network::NetCtl;
  constexpr int SignedOut = static_cast<int>(0x80550006u);
  constexpr int NetworkUnavailable = static_cast<int>(0x8055a02au);
  constexpr int Aborted = static_cast<int>(0x80550012u);
  struct AsyncParameters {
    size_t size = sizeof(AsyncParameters);
    uint64_t affinity = 0;
    int priority = 0;
    uint8_t padding[4] {};
  } async_parameters;
  struct PremiumParameters {
    size_t size = sizeof(PremiumParameters);
    int user_id = 0;
    uint8_t padding[4] {};
    uint64_t features = 1;
    uint8_t reserved[32] {};
  } premium_parameters;
  struct PremiumResult {
    bool authorized = true;
    uint8_t reserved[32] {};
  } premium_result;

  const auto create_request = [&] (bool async) {
    const int request = async
        ? NpCreateAsyncRequest(reinterpret_cast<const NpCreateAsyncRequestParameter*>(
              &async_parameters))
        : NpCreateRequest();
    Check(request > 0, "create NP request");
    return request;
  };
  const auto check_request = [&] (bool async, int expected, auto operation) {
    const int request = create_request(async);
    Check(operation(request) == (async ? OK : expected),
          "NP call separates asynchronous submission from its execution result");
    if (async) {
      int result = 123;
      Check(NpPollAsync(request, &result) == OK && result == expected,
            "NP polling reports the completed operation result");
    }
    Check(NpDeleteRequest(request) == OK, "release completed NP request");
  };

  Config::ConfigOptions options;
  options.printf_direction = Config::LogDirection::Silent;
  Check(!options.network_connected && !options.psn_emulation_enabled,
        "host networking and PSN emulation both require explicit opt-in");
  static std::array<std::array<int, 3>, 4> events {};
  const std::array<NpStateCallbackA, 4> callbacks {
      RecordNpState<0>, RecordNpState<1>, RecordNpState<2>, RecordNpState<3>};
  int mode = 0;
  for (bool network : {false, true}) {
    int previous_network_state = -1;
    for (bool emulate : {false, true}) {
      options.network_connected = network;
      options.psn_emulation_enabled = emulate;
      Config::Load(options);
      Check(Config::IsNetworkConnected() == network && Config::PsnEmulationEnabled() == emulate,
            "loading PSN emulation does not change the independent network option");
      Check(NetCtlInit() == OK, "initialize network state for NP mode");
      int network_state = -1;
      Check(NetCtlGetState(&network_state) == OK && (network || network_state == 0),
            "PSN emulation cannot connect disabled host networking");
      Check(previous_network_state == -1 || previous_network_state == network_state,
            "PSN emulation does not change host network connectivity");
      previous_network_state = network_state;
      const bool connected = network_state == 3;

      Check(NpRegisterStateCallbackA(callbacks[mode], &events[mode]) > 0 &&
                NpCheckCallback() == OK && events[mode][0] == 1 &&
                events[mode][1] == Config::GetUserId() &&
                events[mode][2] == (emulate ? 2 : 1),
            "initial NP callback matches the selected emulated sign-in state");
      ++mode;
      for (int player = 0; player < Config::MAX_PLAYERS; ++player) {
        const int user_id = Config::GetPlayerUserId(player);
        const bool signed_in = emulate && player == 0;
        const int identity_result = signed_in ? OK : SignedOut;
        const int online_result = !signed_in ? SignedOut : connected ? OK : NetworkUnavailable;
        uint32_t state = 99;
        bool signed_up = false;
        Check(NpGetState(user_id, &state) == OK && state == (signed_in ? 2u : 1u) &&
                  NpHasSignedUp(user_id, &signed_up) == OK && signed_up == signed_in,
              "only the primary emulated user has a persistent signed-in account");
        Check(NpGetNpReachabilityState(user_id, &state) == OK &&
                  state == (signed_in && connected ? 2u : 0u),
              "NP reachability requires both the emulated account and host connectivity");

        uint64_t account_id = 0;
        std::array<char, 20> online_id {};
        std::array<char, 36> np_id {};
        std::array<char, 4> country {};
        Check(NpGetAccountIdA(user_id, &account_id) == identity_result &&
                  NpGetOnlineId(user_id, reinterpret_cast<NpOnlineId*>(online_id.data())) ==
                      identity_result &&
                  NpGetNpId(user_id, reinterpret_cast<NpId*>(np_id.data())) == identity_result &&
                  NpGetAccountCountryA(user_id, country.data()) == identity_result,
              "NP identity and account-country getters agree on primary and guest sign-in");
        if (signed_in) {
          Check(account_id != 0 && online_id[0] != 0 && online_id[16] == 0 &&
                    std::strcmp(online_id.data(), np_id.data()) == 0 &&
                    country[0] != 0 && country[1] != 0 && country[2] == 0,
                "emulated account identity and country remain usable while disconnected");
        }

        for (bool async : {false, true}) {
          check_request(async, online_result, [&] (int request) {
            return NpCheckNpReachability(request, user_id);
          });
          uint8_t age = 0;
          check_request(async, identity_result, [&] (int request) {
            return NpGetAccountAge(request, user_id, &age);
          });
          std::array<char, 48> language {};
          check_request(async, identity_result, [&] (int request) {
            return NpGetAccountLanguage2(request, user_id, language.data());
          });
          Check(!signed_in || (age > 0 && language[0] != 0 && language[35] == 0),
                "signed-in account metadata is available independently of host networking");
          premium_parameters.user_id = user_id;
          premium_result.authorized = true;
          check_request(async, online_result, [&] (int request) {
            return NpCheckPremium(request,
                reinterpret_cast<const NpCheckPremiumParameter*>(&premium_parameters),
                reinterpret_cast<NpCheckPremiumResult*>(&premium_result));
          });
          Check(!premium_result.authorized, "PSN emulation does not grant premium eligibility");
          if (player == 0) {
            check_request(async, online_result, [&] (int request) {
              return NpCheckNpAvailability(request, "Kyty", nullptr);
            });
          }
        }
      }
      const int aborted = create_request(true);
      int result = 123;
      Check(NpAbortRequest(aborted) == OK &&
                NpCheckNpReachability(aborted, Config::GetUserId()) == Aborted &&
                NpPollAsync(aborted, &result) == OK && result == Aborted &&
                NpDeleteRequest(aborted) == OK,
            "NP emulation does not turn an aborted request into a successful one");
      NetCtlTerm();
    }
  }
  Config::Load(Config::ConfigOptions {});
}

void TestNpAuthEmulation() {
  Loader::SymbolDatabase symbols;
  Libs::LibNpAuth::InitNet_1_NpAuth(&symbols);
  const auto resolve = [&] (const char* nid) {
    const auto* symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
    Check(symbol != nullptr, "resolve NP authentication exports");
    return symbol->vaddr;
  };
  const auto create = reinterpret_cast<int(KYTY_SYSV_ABI*)()>(resolve("6bwFkosYRQg"));
  const auto create_async = reinterpret_cast<int(KYTY_SYSV_ABI*)(const void*)>(
      resolve("N+mr7GjTvr8"));
  const auto destroy = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(resolve("H8wG9Bk-nPc"));
  const auto poll = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, int*)>(resolve("gjSyfzSsDcE"));
  const auto get_code = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, const void*, void*, int*)>(
      resolve("KI4dHLlTNl0"));
  const auto get_token = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, const void*, void*)>(
      resolve("RdsFVsgSpZY"));
  constexpr int InvalidArgument = static_cast<int>(0x80550301u);
  constexpr int InvalidSize = static_cast<int>(0x80550302u);
  constexpr int ServiceUnavailable = static_cast<int>(0x80550401u);
  constexpr int SignedOut = static_cast<int>(0x80550006u);
  struct AuthorizationCodeParameters {
    size_t size = sizeof(AuthorizationCodeParameters);
    int user_id = 0;
    uint8_t padding[4] {};
    const void* client_id = "test-client";
    const char* scope = "test-scope";
  } code_parameters;
  struct IdTokenParameters {
    size_t size = sizeof(IdTokenParameters);
    int user_id = 0;
    uint8_t padding[4] {};
    const void* client_id = "test-client";
    const void* client_secret = "test-secret";
    const char* scope = "test-scope";
  } token_parameters;
  std::array<uint8_t, 136> code {};
  std::array<uint8_t, 4104> token {};
  const std::array<uint64_t, 3> async_parameters {24, 0, 0};
  int issuer = 0;
  const int invalid_request = create();
  code_parameters.size = 0;
  token_parameters.size = 0;
  Check(invalid_request > 0 &&
            get_code(invalid_request, nullptr, code.data(), &issuer) == InvalidArgument &&
            get_token(invalid_request, nullptr, token.data()) == InvalidArgument &&
            get_code(invalid_request, &code_parameters, code.data(), &issuer) == InvalidSize &&
            get_token(invalid_request, &token_parameters, token.data()) == InvalidSize &&
            destroy(invalid_request) == OK,
        "NP authentication rejects missing and undersized user parameters");
  code_parameters.size = sizeof(code_parameters);
  token_parameters.size = sizeof(token_parameters);

  Config::ConfigOptions options;
  options.printf_direction = Config::LogDirection::Silent;
  for (bool network : {false, true}) {
    for (bool emulate : {false, true}) {
      options.network_connected = network;
      options.psn_emulation_enabled = emulate;
      Config::Load(options);
      for (int player = 0; player < Config::MAX_PLAYERS; ++player) {
        code_parameters.user_id = Config::GetPlayerUserId(player);
        token_parameters.user_id = code_parameters.user_id;
        const int expected = emulate && player == 0 ? ServiceUnavailable : SignedOut;
        for (bool async : {false, true}) {
          for (bool id_token : {false, true}) {
            const int request = async ? create_async(async_parameters.data()) : create();
            Check(request > 0, "create NP authentication request");
            code.fill(0xff);
            token.fill(0xff);
            issuer = -1;
            const int result = id_token
                ? get_token(request, &token_parameters, token.data())
                : get_code(request, &code_parameters, code.data(), &issuer);
            Check(result == (async ? OK : expected),
                  "NP authentication distinguishes an unavailable service from sign-out");
            if (async) {
              int completion = 123;
              Check(poll(request, &completion) == OK && completion == expected,
                    "asynchronous NP authentication delivers the actual failure");
            }
            const auto zero = [] (uint8_t value) { return value == 0; };
            Check(id_token ? std::all_of(token.begin(), token.end(), zero)
                           : std::all_of(code.begin(), code.end(), zero) && issuer == 0,
                  "PSN emulation does not fabricate authorization codes or ID tokens");
            Check(destroy(request) == OK, "release NP authentication request");
          }
        }
      }
    }
  }
  Config::Load(Config::ConfigOptions {});
}

void CheckEtherAddressFormatting() {
  Loader::SymbolDatabase symbols;
  Libs::LibNet::InitNet_1_Net(&symbols);
  const auto *format_symbol = symbols.FindByNid("v6M4txecCuo", Loader::SymbolType::Func);
  const auto *errno_symbol = symbols.FindByNid("HQOwnfMGipQ", Loader::SymbolType::Func);
  Check(format_symbol && errno_symbol, "Ethernet formatting and errno exports resolve");
  using Format = int (KYTY_SYSV_ABI *)(const Libs::Network::Net::NetEtherAddr *, char *, size_t);
  using Errno = int *(KYTY_SYSV_ABI *)();
  const auto format = reinterpret_cast<Format>(format_symbol->vaddr);
  auto *net_errno = reinterpret_cast<Errno>(errno_symbol->vaddr)();
  for (const auto address : {Libs::Network::Net::NetEtherAddr{},
                             Libs::Network::Net::NetEtherAddr{{0x01, 0x23, 0x45, 0xab, 0xcd, 0xef}}}) {
    const auto *expected = address.data[0] == 0 ? "00:00:00:00:00:00" : "01:23:45:ab:cd:ef";
    for (const size_t size : {18u, 127u}) {
      std::array<char, 128> text;
      text.fill('!');
      Check(format(&address, text.data(), size) == OK &&
                std::strcmp(text.data(), expected) == 0 && text[18] == '!',
            "Ethernet formatting accepts exact and larger buffers");
    }
  }
  const Libs::Network::Net::NetEtherAddr address{};
  std::array<char, 18> text;
  text.fill('!');
  Check(format(&address, text.data(), 17) == Libs::Network::NET_ERROR_EINVAL &&
            *net_errno == Libs::Posix::POSIX_EINVAL &&
            std::all_of(text.begin(), text.end(), [](char c) { return c == '!'; }) &&
            format(nullptr, text.data(), text.size()) == Libs::Network::NET_ERROR_EINVAL &&
            format(&address, nullptr, text.size()) == Libs::Network::NET_ERROR_EINVAL,
        "Ethernet formatting rejects invalid arguments without writing output");
}

void CheckSocketWakeup() {
  namespace Net = Libs::Network::Net;
  Loader::SymbolDatabase symbols;
  Libs::LibNet::InitNet_1_Net(&symbols);
  Libs::InitLibKernel_1(&symbols);
  const auto *shutdown_symbol = symbols.Find(
      {"TUuiYS2kE8s", "Posix", "libkernel", Loader::SymbolType::Func});
  Check(shutdown_symbol != nullptr, "POSIX shutdown export resolves");
  const auto shutdown = reinterpret_cast<int (KYTY_SYSV_ABI *)(int, int)>(shutdown_symbol->vaddr);
  const auto *connect_symbol = symbols.Find(
      {"OXXX4mUk3uk", "Net", "Net", Loader::SymbolType::Func});
  const auto *getsockopt_symbol = symbols.Find(
      {"xphrZusl78E", "Net", "Net", Loader::SymbolType::Func});
  const auto *setsockopt_symbol = symbols.Find(
      {"2mKX2Spso7I", "Net", "Net", Loader::SymbolType::Func});
  const auto *send_symbol = symbols.Find(
      {"beRjXBn-z+o", "Net", "Net", Loader::SymbolType::Func});
  const auto *sendto_symbol = symbols.Find(
      {"gvD1greCu0A", "Net", "Net", Loader::SymbolType::Func});
  const auto *recv_symbol = symbols.Find(
      {"9wO9XrMsNhc", "Net", "Net", Loader::SymbolType::Func});
  const auto *recvfrom_symbol = symbols.Find(
      {"304ooNZxWDY", "Net", "Net", Loader::SymbolType::Func});
  const auto *errno_symbol = symbols.Find(
      {"HQOwnfMGipQ", "Net", "Net", Loader::SymbolType::Func});
  Check(connect_symbol && getsockopt_symbol && setsockopt_symbol && send_symbol && sendto_symbol &&
            recv_symbol && recvfrom_symbol && errno_symbol,
        "Net socket and errno exports resolve with the guest ABI versions");
  using Connect = int (KYTY_SYSV_ABI *)(int, const void *, uint32_t);
  using Getsockopt = int (KYTY_SYSV_ABI *)(int, int, int, void *, uint32_t *);
  using Setsockopt = int (KYTY_SYSV_ABI *)(int, int, int, const void *, uint32_t);
  using Send = int (KYTY_SYSV_ABI *)(int, const void *, size_t, int);
  using Sendto = int (KYTY_SYSV_ABI *)(int, const void *, size_t, int, const void *, uint32_t);
  using Recv = int (KYTY_SYSV_ABI *)(int, void *, size_t, int);
  using Recvfrom = int (KYTY_SYSV_ABI *)(int, void *, size_t, int, void *, uint32_t *);
  using Errno = int *(KYTY_SYSV_ABI *)();
  const auto net_connect = reinterpret_cast<Connect>(connect_symbol->vaddr);
  const auto net_getsockopt = reinterpret_cast<Getsockopt>(getsockopt_symbol->vaddr);
  const auto net_setsockopt = reinterpret_cast<Setsockopt>(setsockopt_symbol->vaddr);
  const auto net_send = reinterpret_cast<Send>(send_symbol->vaddr);
  const auto net_sendto = reinterpret_cast<Sendto>(sendto_symbol->vaddr);
  const auto net_recv = reinterpret_cast<Recv>(recv_symbol->vaddr);
  const auto net_recvfrom = reinterpret_cast<Recvfrom>(recvfrom_symbol->vaddr);
  auto *net_errno = reinterpret_cast<Errno>(errno_symbol->vaddr)();
  const auto [reader, writer] = CreateTcpPair();
  const int enabled = 1;
  Check(Net::Setsockopt(writer, 6, 1, &enabled, sizeof(enabled)) == 0,
        "enable TCP_NODELAY");
  int socket_error = -1;
  uint32_t error_size = sizeof(socket_error);
  *Libs::Posix::GetErrorAddr() = Libs::Posix::POSIX_EINVAL;
  *net_errno = Libs::Posix::POSIX_EINVAL;
  Check(net_getsockopt(writer, 0xffff, 0x1007, &socket_error, &error_size) == 0 &&
            socket_error == 0 && error_size == sizeof(socket_error) &&
            *net_errno == Libs::Posix::POSIX_EINVAL &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EINVAL,
        "Net SO_ERROR reports socket status without changing either guest errno");
  Check(net_getsockopt(writer, 0xffff, 0x1007, nullptr, &error_size) ==
            Libs::Network::NET_ERROR_EFAULT && *net_errno == Libs::Posix::POSIX_EFAULT,
        "Net getsockopt translates an invalid output buffer");

  std::array<uint64_t, 16> readable {};
  const auto bit = uint64_t {1} << (reader % 64);
  readable[reader / 64] = bit;
  const std::array<int64_t, 2> immediate {0, 0};
  Check(Net::Select(reader + 1, readable.data(), nullptr, nullptr,
                    immediate.data()) == 0 && readable[reader / 64] == 0,
        "empty socket is not readable");
  const char payload[] = "wake";
  *net_errno = Libs::Posix::POSIX_EINVAL;
  Check(net_send(writer, payload, sizeof(payload), 0) == sizeof(payload) &&
            *net_errno == Libs::Posix::POSIX_EINVAL,
        "Net send forwards bytes and preserves errno on success");
  readable[reader / 64] = bit;
  const std::array<int64_t, 2> deadline {1, 0};
  Check(Net::Select(reader + 1, readable.data(), nullptr, nullptr,
                    deadline.data()) == 1 && readable[reader / 64] == bit,
        "select reports the guest descriptor after wake");
  std::array<char, sizeof(payload)> received {};
  Check(net_recv(reader, received.data(), received.size(), 0x42) == sizeof(payload) &&
            std::memcmp(received.data(), payload, sizeof(payload)) == 0 &&
            *net_errno == Libs::Posix::POSIX_EINVAL,
        "Net receive forwards PEEK and WAITALL without consuming bytes");
  received.fill(0);
  Check(net_recv(reader, received.data(), received.size(), 0x40) == sizeof(payload) &&
            std::memcmp(received.data(), payload, sizeof(payload)) == 0,
        "Net receive consumes the same bytes after peeking");
#if !defined(_WIN32)
  Check(Net::Recv(reader, received.data(), received.size(), 0x80) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK,
        "empty nonblocking receive translates guest errno");
  Check(net_recv(reader, received.data(), received.size(), 0x80) ==
            Libs::Network::NET_ERROR_EWOULDBLOCK &&
            *net_errno == Libs::Posix::POSIX_EWOULDBLOCK,
        "Net nonblocking receive translates POSIX failure and Net errno");
#endif
  const int datagram = Net::Socket(2, 2, 0);
  const int datagram_writer = Net::Socket(2, 2, 0);
  std::array<uint8_t, 16> address {16, 2, 0, 0, 127, 0, 0, 1};
  std::array<uint8_t, 16> peer {}, expected_peer {};
  uint32_t address_size = address.size(), peer_size = peer.size();
  uint32_t expected_peer_size = expected_peer.size();
  Check(datagram >= 0 && datagram_writer >= 0 &&
            Net::Bind(datagram, address.data(), address.size()) == 0 &&
            Net::Bind(datagram_writer, address.data(), address.size()) == 0 &&
            Net::Getsockname(datagram, address.data(), &address_size) == 0 &&
            Net::Getsockname(datagram_writer, expected_peer.data(), &expected_peer_size) == 0 &&
            Net::Setsockopt(datagram, 0xffff, 0x1200, &enabled, sizeof(enabled)) == 0,
        "create nonblocking loopback datagrams for Net ABI verification");
  *net_errno = Libs::Posix::POSIX_EINVAL;
  *Libs::Posix::GetErrorAddr() = Libs::Posix::POSIX_EINVAL;
  for (const int option : {0x1001, 0x1002}) {
    constexpr int requested = 16384;
    int actual = 0;
    uint32_t size = sizeof(actual);
    Check(net_setsockopt(datagram, 0xffff, option, &requested, sizeof(requested)) == 0 &&
              net_getsockopt(datagram, 0xffff, option, &actual, &size) == 0 &&
              actual >= requested && size == sizeof(actual),
          "Net UDP send and receive buffers accept guest option numbers");
  }
  for (const int value : {1, 0}) {
    int actual = -1;
    uint32_t size = sizeof(actual);
    Check(net_setsockopt(datagram, 0xffff, 0x20, &value, sizeof(value)) == 0 &&
              net_getsockopt(datagram, 0xffff, 0x20, &actual, &size) == 0 &&
              actual == value && size == sizeof(actual),
          "Net UDP broadcast option can be enabled and disabled");
  }
  int timeout = 0;
  int *timeout_value = &timeout;
#if defined(__linux__)
  int broadcast = -1;
  uint32_t broadcast_size = sizeof(broadcast);
  Check(net_setsockopt(datagram, 0xffff, 0x10000, &enabled, sizeof(enabled)) == 0 &&
            net_getsockopt(datagram, 0xffff, 0x20, &broadcast, &broadcast_size) == 0 &&
            broadcast == 0,
        "preserving the all-ones destination does not enable broadcast permission");
  const long page_size = sysconf(_SC_PAGESIZE);
  Check(page_size > 0, "get host page size for socket timeout boundary");
  void *timeout_pages = mmap(nullptr, page_size * 2, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Check(timeout_pages != MAP_FAILED &&
            mprotect(static_cast<char *>(timeout_pages) + page_size, page_size,
                     PROT_NONE) == 0,
        "guard memory after the four-byte socket timeout");
  timeout_value = reinterpret_cast<int *>(static_cast<char *>(timeout_pages) +
                                           page_size - sizeof(int));
#endif
  for (const int value : {1500000, 0, -1}) {
    *timeout_value = value;
    Check(net_setsockopt(datagram, 0xffff, 0x1105, timeout_value, sizeof(int)) == 0,
          "Net send timeout reads a four-byte microsecond value");
    *timeout_value = -2;
    uint32_t size = sizeof(int);
    Check(net_getsockopt(datagram, 0xffff, 0x1105, timeout_value, &size) == 0 &&
              *timeout_value == std::max(value, 0) && size == sizeof(int),
          "Net send timeout returns four-byte microseconds and disables nonpositive values");
  }
#if defined(__linux__)
  Check(munmap(timeout_pages, page_size * 2) == 0, "free socket timeout guard pages");
#endif
  Check(*net_errno == Libs::Posix::POSIX_EINVAL &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EINVAL,
        "successful Net socket option calls preserve both guest errno values");
  Check(net_setsockopt(datagram, 0xffff, 0x1105, nullptr, sizeof(timeout)) ==
            Libs::Network::NET_ERROR_EFAULT && *net_errno == Libs::Posix::POSIX_EFAULT &&
            net_getsockopt(datagram, 0xffff, 0x1105, &timeout, nullptr) ==
            Libs::Network::NET_ERROR_EFAULT && *net_errno == Libs::Posix::POSIX_EFAULT,
        "Net socket options reject null value and length pointers");
  uint32_t short_size = sizeof(timeout) - 1;
  Check(net_setsockopt(datagram, 0xffff, 0x1105, &timeout, short_size) ==
            Libs::Network::NET_ERROR_EINVAL && *net_errno == Libs::Posix::POSIX_EINVAL &&
            net_getsockopt(datagram, 0xffff, 0x1105, &timeout, &short_size) ==
            Libs::Network::NET_ERROR_EINVAL && *net_errno == Libs::Posix::POSIX_EINVAL,
        "Net send timeout rejects undersized values");
  uint32_t option_size = sizeof(timeout);
  Check(net_setsockopt(datagram, 0xffff, 0x7fffffff, &timeout, option_size) ==
            Libs::Network::NET_ERROR_ENOPROTOOPT &&
            *net_errno == Libs::Posix::POSIX_ENOPROTOOPT &&
            net_getsockopt(datagram, 0xffff, 0x7fffffff, &timeout, &option_size) ==
            Libs::Network::NET_ERROR_ENOPROTOOPT &&
            *net_errno == Libs::Posix::POSIX_ENOPROTOOPT,
        "Net unknown socket options return protocol-option errors");
#if defined(__linux__)
  Check(net_setsockopt(datagram, 0xffff, 0x1007, &timeout, option_size) ==
            Libs::Network::NET_ERROR_ENOPROTOOPT &&
            *net_errno == Libs::Posix::POSIX_ENOPROTOOPT,
        "Net native protocol-option errors retain their guest error code");
#endif
  received.fill(0);
  *net_errno = Libs::Posix::POSIX_EINVAL;
  Check(net_sendto(datagram_writer, payload, sizeof(payload), 0,
                   address.data(), address_size) == sizeof(payload) &&
            *net_errno == Libs::Posix::POSIX_EINVAL,
        "Net sendto delivers to a guest sockaddr and preserves errno on success");
  Check(net_recvfrom(datagram, received.data(), received.size(), 0,
                     peer.data(), &peer_size) == sizeof(payload) &&
            std::memcmp(received.data(), payload, sizeof(payload)) == 0 &&
            peer_size == expected_peer_size && peer == expected_peer &&
            *net_errno == Libs::Posix::POSIX_EINVAL,
        "Net recvfrom returns datagram bytes and sender address while preserving errno");
  Check(net_recvfrom(datagram, received.data(), received.size(), 0, nullptr, nullptr) ==
            Libs::Network::NET_ERROR_EWOULDBLOCK &&
            *net_errno == Libs::Posix::POSIX_EWOULDBLOCK,
        "Net recvfrom translates nonblocking failure with an omitted sender address");
  *net_errno = Libs::Posix::POSIX_EINVAL;
  Check(net_connect(datagram_writer, address.data(), address_size) == 0 &&
            *net_errno == Libs::Posix::POSIX_EINVAL &&
            net_sendto(datagram_writer, payload, sizeof(payload), 0, nullptr, 0) ==
                sizeof(payload) && *net_errno == Libs::Posix::POSIX_EINVAL &&
            net_recvfrom(datagram, received.data(), received.size(), 0, nullptr, nullptr) ==
                sizeof(payload) && std::memcmp(received.data(), payload, sizeof(payload)) == 0,
        "Net connect selects the peer used by sendto with an omitted destination");
  Check(net_connect(-1, address.data(), address_size) == Libs::Network::NET_ERROR_EBADF &&
            *net_errno == Libs::Posix::POSIX_EBADF,
        "Net connect translates an invalid socket");
  Check(net_sendto(-1, payload, sizeof(payload), 0, address.data(), address_size) ==
            Libs::Network::NET_ERROR_EBADF && *net_errno == Libs::Posix::POSIX_EBADF,
        "Net sendto translates an invalid socket");
  Check(Net::SocketClose(datagram) == 0 && Net::SocketClose(datagram_writer) == 0,
        "close Net loopback datagrams");
  Check(net_send(-1, payload, sizeof(payload), 0) == Libs::Network::NET_ERROR_EBADF &&
            *net_errno == Libs::Posix::POSIX_EBADF,
        "Net send translates an invalid socket instead of returning POSIX minus one");
  Check(net_recv(reader, nullptr, received.size(), 0) == Libs::Network::NET_ERROR_EFAULT &&
            *net_errno == Libs::Posix::POSIX_EFAULT,
        "Net receive translates an invalid output buffer");
  Check(net_send(writer, payload, sizeof(payload), 0x100000) ==
            Libs::Network::NET_ERROR_EOPNOTSUPP &&
            *net_errno == Libs::Posix::POSIX_EOPNOTSUPP,
        "Net send preserves the backend's unsupported crypto flag error");
#if defined(__linux__)
  const int disconnected = Net::Socket(2, 1, 0);
  Check(disconnected >= 0, "create unconnected socket for broken pipe check");
  const auto previous_sigpipe = std::signal(SIGPIPE, SIG_DFL);
  Check(previous_sigpipe != SIG_ERR, "set default SIGPIPE disposition for Net send");
  const auto broken_send = net_send(disconnected, payload, sizeof(payload), 0);
  const auto broken_sendto = net_sendto(disconnected, payload, sizeof(payload), 0, nullptr, 0);
  std::signal(SIGPIPE, previous_sigpipe);
  Check(broken_send == Libs::Network::NET_ERROR_EPIPE &&
            broken_sendto == Libs::Network::NET_ERROR_EPIPE &&
            *net_errno == Libs::Posix::POSIX_EPIPE,
        "Net send and sendto report a broken pipe without raising host SIGPIPE");
  Check(Net::SocketClose(disconnected) == 0, "close unconnected socket");
#endif
#if defined(_WIN32)
  CheckSocketReceiveBuffer(reader, writer);
  CheckSocketReceiveConcurrency();
#endif
  const auto [shutdown_reader, shutdown_writer] = CreateTcpPair();
  const auto ready_to_read = [](int fd) {
    std::array<uint64_t, 16> readable {};
    readable[fd / 64] = uint64_t {1} << (fd % 64);
    const std::array<int64_t, 2> timeout {2, 0};
    return Net::Select(fd + 1, readable.data(), nullptr, nullptr, timeout.data()) == 1;
  };
  Check(shutdown(-1, 1) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF &&
            shutdown(shutdown_writer, 3) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EINVAL,
        "shutdown rejects invalid descriptors and directions");
  Check(Net::Send(shutdown_writer, "x", 1, 0) == 1 && shutdown(shutdown_writer, 1) == 0 &&
            ready_to_read(shutdown_reader) &&
            Net::Recv(shutdown_reader, received.data(), 1, 0) == 1 && received[0] == 'x' &&
            ready_to_read(shutdown_reader) &&
            Net::Recv(shutdown_reader, received.data(), 1, 0) == 0 &&
            Net::Send(shutdown_reader, "y", 1, 0) == 1 &&
            ready_to_read(shutdown_writer) &&
            Net::Recv(shutdown_writer, received.data(), 1, 0) == 1 && received[0] == 'y',
        "write shutdown drains queued bytes, signals EOF, and preserves reverse traffic");
  Check(Net::SocketClose(shutdown_reader) == 0 && Net::SocketClose(shutdown_writer) == 0,
        "close half-shutdown sockets");
  const int encrypted = Net::Socket(2, 6, 0);
  int crypto = -1;
  uint32_t crypto_size = sizeof(crypto);
  Check(encrypted >= 0 &&
            Net::Getsockopt(encrypted, 0xffff, 0x20000, &crypto, &crypto_size) == 0 &&
            crypto == 0,
        "UDPP2P encryption defaults to disabled");
  for (const int setting : {7, 0}) {
    Check(Net::Setsockopt(encrypted, 0xffff, 0x20000, &setting, sizeof(setting)) == 0 &&
              Net::Getsockopt(encrypted, 0xffff, 0x20000, &crypto, &crypto_size) == 0 &&
              crypto == (setting != 0),
          "UDPP2P encryption configuration retains normalized enable and disable values");
    Check(Net::Send(encrypted, "x", 1, 0) == -1 &&
              *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EOPNOTSUPP,
          "UDPP2P configuration never exposes unframed plaintext transport");
  }
  std::array<uint8_t, 16> p2p_address {16, 2, 0x0e, 0x4a, 127, 0, 0, 1, 0x1e, 0x61};
  Check(Net::Bind(encrypted, p2p_address.data(), p2p_address.size()) == 0,
        "bind UDPP2P physical and virtual ports");
  char untouched = '!';
  auto source = p2p_address;
  uint32_t source_size = source.size();
  Check(Net::Recvfrom(encrypted, &untouched, 1, 0x80, source.data(), &source_size) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK,
        "per-call nonblocking UDPP2P receive reports an actually empty queue");
  Check(Net::Setsockopt(encrypted, 0xffff, 0x1200, &enabled, sizeof(enabled)) == 0 &&
            Net::Setsockopt(encrypted, 0xffff, 0x20000, &enabled, sizeof(enabled)) == 0 &&
            Net::Recvfrom(encrypted, &untouched, 1, 0, source.data(), &source_size) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK &&
            untouched == '!' && source == p2p_address && source_size == source.size(),
        "empty encrypted nonblocking receive preserves all caller outputs");
  const int raw_sender = Net::Socket(2, 2, 0);
  Check(raw_sender >= 0 &&
            Net::Sendto(raw_sender, "pending", 7, 0, p2p_address.data(), p2p_address.size()) == 7,
        "queue a datagram requiring unsupported UDPP2P processing");
  const auto pending_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (Net::Recv(encrypted, &untouched, 1, 0) == -1 &&
         *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EWOULDBLOCK &&
         std::chrono::steady_clock::now() < pending_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  Check(*Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EOPNOTSUPP &&
            Net::Recv(encrypted, &untouched, 1, 0) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EOPNOTSUPP && untouched == '!',
        "queued packets remain queued and unsupported instead of masquerading as empty");
  Check(Net::SocketClose(encrypted) == 0 && Net::SocketClose(raw_sender) == 0,
        "close UDPP2P readiness fixtures");
  Check(Net::SocketClose(writer) == 0, "close wake writer");
  *net_errno = Libs::Posix::POSIX_EINVAL;
  Check(net_recv(reader, received.data(), received.size(), 0) == 0 &&
            *net_errno == Libs::Posix::POSIX_EINVAL,
        "Net receive returns EOF without replacing errno");
  Check(Net::SocketClose(reader) == 0, "close wake reader");
  readable[reader / 64] = bit;
  Check(Net::Select(reader + 1, readable.data(), nullptr, nullptr,
                    immediate.data()) == -1 &&
            *Libs::Posix::GetErrorAddr() == Libs::Posix::POSIX_EBADF &&
            readable[reader / 64] == bit,
        "closed descriptor fails without clearing input fd_set");
}

} // namespace

int main(int argc, char** argv) {
  Common::InitializeThreads();
  Common::Subsystems subsystems;
  subsystems.Initialize<Config::Lifecycle>();
  Config::ConfigOptions options;
  options.printf_direction = Config::LogDirection::Silent;
  Config::Load(options);
  subsystems.Initialize<Log::Lifecycle>();
  // Guest threads allocate their TLS in guest memory.
  subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();

  if (argc == 2 && std::string_view(argv[1]) == "--network-only") {
#if defined(__linux__)
    TestNetCtlHostIpv4();
#endif
    TestNpEmulation();
    TestNpAuthEmulation();
    subsystems.Destroy();
    std::printf("KernelFileSystemTests: network cases passed\n");
    return 0;
  }

  TestMutexHandoff();
  TestStaticRwlockDestroy();
  TestSignalWaitsForRunningHandler();
  TestSelfRaiseHoldsOtherRaises();
  TestThreadCreatedInHandlerTakesSignals();
  TestExitedThreadLifetime();
  if (argc == 2 && std::string_view(argv[1]) == "--mutex-only") {
    subsystems.Destroy();
    std::printf("KernelFileSystemTests: mutex cases passed\n");
    return 0;
  }

  Check(SDL_InitSubSystem(SDL_INIT_VIDEO), "initialize Vulkan test video");
  auto graphics = std::make_unique<Libs::Graphics::WindowContext>();
  graphics->graphic_ctx.screen_width = 64;
  graphics->graphic_ctx.screen_height = 64;
  graphics->window = SDL_CreateWindow("KernelFileSystemTests", 64, 64,
                                      SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
  Check(graphics->window != nullptr, "create hidden Vulkan test window");
  graphics->CreateVulkan();

  TempDirectory temporary;
  CheckOpenFileCoherence(temporary.Path());
  FileSystem::Initialize();
  TestSysmoduleReferences();
  TestAudioPropagationSourceDestroyExport();
  TestSystemServiceEntitlementEvents();
  TestAddContent(temporary.Path());
  TestRandomDevices();
  TestFileDescriptorFlags();
  TestSharedDescriptorTable();
  TestSessionSignalingDescriptors();
  CheckMountRoot(temporary.Path());
  CheckUnmappedPaths(temporary.Path());
  CheckArchiveMount(temporary.Path());
  CheckReadOnlyAppFolder(temporary.Path());
  CheckUnicodePaths(temporary.Path());
  CheckUnicodeLogPath(temporary.Path());
  CheckDirectoryStream(temporary.Path());
  CheckAprPaths(temporary.Path());
  FileSystem::Mount(temporary.Path(), "/savedata0");
  TestSaveOpenVisibility();
  TestStatTimes();
  TestUtimes();
  TestFsync();
  TestSaveTruncate();
  TestSaveWritev();
  TestAioBatches();
  CheckSaveRename(temporary.Path(), "first-save");
  CheckSaveRename(temporary.Path(), "replacement-save");
  TestPosixRename(temporary.Path());
  TestRelativeMountRenameStaging(temporary.Path());
  TestPosixMlock();
  CheckSocketWakeup();
  FileSystem::Shutdown();
  CheckEtherAddressFormatting();
#if defined(__linux__)
  TestNetCtlHostIpv4();
#endif
  TestNpEmulation();
  TestNpAuthEmulation();
  TestNpWebApi2Memory();
  TestNpCommerceDialog();
  graphics.reset();
  subsystems.Destroy();

  std::printf("KernelFileSystemTests: all cases passed\n");
  return 0;
}
