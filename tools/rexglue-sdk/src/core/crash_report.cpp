// Crash reports (rex/crash_report.h). The code runs in the crashed thread,
// possibly in a signal handler, so it only uses fixed buffers and low-level
// file functions, and writes the most important lines first.

#include <rex/crash_report.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include "platform_win.h"
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#if REX_PLATFORM_MAC
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>
#include <unwind.h>
#endif

namespace rex::arch {

namespace {

constexpr int kMaxFrames = 48;

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_written{false};
CrashGuestLookup g_lookup = nullptr;
std::filesystem::path::value_type g_path[1024] = {};
std::terminate_handler g_previous_terminate = nullptr;

#if REX_PLATFORM_WIN32
HANDLE g_file = INVALID_HANDLE_VALUE;
LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;
#else
int g_file = -1;
#endif

void Write(const char* text) {
  const size_t length = std::strlen(text);
#if REX_PLATFORM_WIN32
  DWORD written;
  if (g_file != INVALID_HANDLE_VALUE)
    WriteFile(g_file, text, DWORD(length), &written, nullptr);
  if (HANDLE error = GetStdHandle(STD_ERROR_HANDLE); error && error != INVALID_HANDLE_VALUE)
    WriteFile(error, text, DWORD(length), &written, nullptr);
#else
  if (g_file >= 0 && write(g_file, text, length) < 0) {
  }
  if (write(STDERR_FILENO, text, length) < 0) {
  }
#endif
}

const char* FileName(const char* path) {
  const char* name = path;
  for (const char* c = path; *c; ++c) {
    if (*c == '/' || *c == '\\')
      name = c + 1;
  }
  return name;
}

void WriteFrame(int index, uint64_t address) {
  char line[512];
  char module[260] = "?";
  uint64_t base = 0;
  const char* symbol = nullptr;
#if REX_PLATFORM_WIN32
  HMODULE handle = nullptr;
  if (address && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(address), &handle) &&
      handle) {
    base = reinterpret_cast<uint64_t>(handle);
    GetModuleFileNameA(handle, module, sizeof(module) - 1);
  }
#else
  Dl_info info = {};
  if (dladdr(reinterpret_cast<void*>(address), &info) && info.dli_fname) {
    base = reinterpret_cast<uint64_t>(info.dli_fbase);
    std::snprintf(module, sizeof(module), "%s", FileName(info.dli_fname));
    symbol = info.dli_sname;
  }
#endif
  int length = std::snprintf(line, sizeof(line), "%2d  %s+0x%llx", index, FileName(module),
                             static_cast<unsigned long long>(address - base));
  uint32_t guest = 0, offset = 0;
  if (g_lookup && g_lookup(address, guest, offset)) {
    length += std::snprintf(line + length, sizeof(line) - length, "  sub_%08X+0x%x", guest, offset);
  } else if (symbol) {
    length += std::snprintf(line + length, sizeof(line) - length, "  %.200s", symbol);
  }
  std::snprintf(line + length, sizeof(line) - length, "\n");
  Write(line);
}

#if REX_PLATFORM_WIN32

void WriteStack(void* context) {
  if (!context) {
    void* frames[kMaxFrames];
    const int count = RtlCaptureStackBackTrace(1, kMaxFrames, frames, nullptr);
    for (int i = 0; i < count; ++i)
      WriteFrame(i, reinterpret_cast<uint64_t>(frames[i]));
    return;
  }
  CONTEXT frame = *static_cast<CONTEXT*>(context);
  // The first address is 0 after a call of a null pointer.
  for (int i = 0; i < kMaxFrames && (!i || frame.Rip); ++i) {
    WriteFrame(i, frame.Rip);
    DWORD64 image_base = 0;
    if (PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(frame.Rip, &image_base, nullptr)) {
      void* handler_data = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, frame.Rip, function, &frame, &handler_data,
                       &establisher, nullptr);
    } else {
      // A leaf function, or a jump to an address without code: the return
      // address is on top of the stack.
      uint64_t next = 0;
      SIZE_T read = 0;
      if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(frame.Rsp), &next,
                             sizeof(next), &read))
        break;
      frame.Rip = next;
      frame.Rsp += 8;
    }
  }
}

LONG WINAPI UnhandledException(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD& record = *info->ExceptionRecord;
  char what[96];
  // C++ exceptions of the Microsoft and the GNU runtime. The former ends up in
  // Terminated, which knows the reason.
  const bool cpp = record.ExceptionCode == 0xE06D7363 || record.ExceptionCode == 0x20474343;
  if (cpp && g_previous_filter)
    g_previous_filter(info);
  if (cpp) {
    WriteCrashReport("Unhandled C++ exception", nullptr, info->ContextRecord);
  } else if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2) {
    const ULONG_PTR kind = record.ExceptionInformation[0];
    std::snprintf(what, sizeof(what), "Access violation (%s)",
                  kind == 0 ? "read" : kind == 1 ? "write" : "execute");
    const uint64_t address = record.ExceptionInformation[1];
    WriteCrashReport(what, &address, info->ContextRecord);
  } else {
    std::snprintf(what, sizeof(what), "Exception 0x%08lX", record.ExceptionCode);
    WriteCrashReport(what, nullptr, info->ContextRecord);
  }
  // Windows closes the game and logs the error as usual.
  return g_previous_filter ? g_previous_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

#else

struct UnwindState {
  uint64_t start;  // The frames before this one belong to the signal handler.
  bool started;
  int count;
};

_Unwind_Reason_Code UnwindFrame(_Unwind_Context* unwind, void* data) {
  auto& state = *static_cast<UnwindState*>(data);
  const uint64_t address = _Unwind_GetIP(unwind);
  if (!address)
    return _URC_END_OF_STACK;
  if (!state.started && address != state.start)
    return _URC_NO_REASON;
  state.started = true;
  WriteFrame(state.count++, address);
  return state.count < kMaxFrames ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void WriteStack(void* context) {
  UnwindState state = {0, true, 0};
  if (context) {
    const auto& machine = static_cast<ucontext_t*>(context)->uc_mcontext;
#if REX_ARCH_AMD64 && defined(__linux__)
    state.start = uint64_t(machine.gregs[REG_RIP]);
    state.started = false;
#elif REX_ARCH_ARM64 && defined(__linux__)
    state.start = machine.pc;
    state.started = false;
#else
    (void)machine;
#endif
  }
  _Unwind_Backtrace(UnwindFrame, &state);
  if (!state.count && context) {
    // A jump to an address without code can't be unwound: show who jumped, and
    // what looks like return addresses into the game further up the stack.
    WriteFrame(state.count++, state.start);
#if REX_ARCH_AMD64 && defined(__linux__)
    const auto& machine = static_cast<ucontext_t*>(context)->uc_mcontext;
    const auto* stack = reinterpret_cast<const uint64_t*>(machine.gregs[REG_RSP]);
    WriteFrame(state.count++, stack[0]);
    uint32_t guest, offset;
    for (int i = 1; i < 256 && g_lookup && state.count < 16; ++i) {
      if (g_lookup(stack[i], guest, offset))
        WriteFrame(state.count++, stack[i]);
    }
#endif
  }
}

#endif

[[noreturn]] void Terminated() {
  char what[256] = "The program was terminated";
  if (std::exception_ptr exception = std::current_exception()) {
    try {
      std::rethrow_exception(exception);
    } catch (const std::exception& error) {
      std::snprintf(what, sizeof(what), "Unhandled C++ exception: %.200s", error.what());
    } catch (...) {
      std::snprintf(what, sizeof(what), "Unhandled C++ exception");
    }
  }
  WriteCrashReport(what, nullptr, nullptr);
  if (g_previous_terminate)
    g_previous_terminate();
  std::abort();
}

}  // namespace

void EnableCrashReports(const std::filesystem::path& path, CrashGuestLookup lookup) {
  const auto& native = path.native();
  if (native.size() >= std::size(g_path))
    return;
  std::copy(native.begin(), native.end(), g_path);
  g_path[native.size()] = 0;
  g_lookup = lookup;
  if (g_enabled.exchange(true))
    return;
  g_previous_terminate = std::set_terminate(Terminated);
#if REX_PLATFORM_WIN32
  g_previous_filter = SetUnhandledExceptionFilter(UnhandledException);
#endif
}

void WriteCrashReport(const char* what, const uint64_t* fault_address, void* context) {
  if (!g_enabled || g_written.exchange(true))
    return;
#if REX_PLATFORM_WIN32
  g_file = CreateFileW(g_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
#else
  g_file = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
  char line[400];
  const std::time_t now = std::time(nullptr);
  char when[32] = "";
  if (const std::tm* local = std::localtime(&now))
    std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", local);
  std::snprintf(line, sizeof(line), "\nThe game crashed (%s)\n%s\n", when, what);
  Write(line);
  if (fault_address) {
    std::snprintf(line, sizeof(line), "Address: 0x%llx\n",
                  static_cast<unsigned long long>(*fault_address));
    Write(line);
  }
#if !REX_PLATFORM_WIN32
  char thread[32] = "";
  if (!pthread_getname_np(pthread_self(), thread, sizeof(thread)) && thread[0]) {
    std::snprintf(line, sizeof(line), "Thread: %s\n", thread);
    Write(line);
  }
#endif
  Write("Call stack:\n");
  WriteStack(context);
#if REX_PLATFORM_WIN32
  if (g_file != INVALID_HANDLE_VALUE)
    CloseHandle(g_file);
#else
  if (g_file >= 0)
    close(g_file);
#endif
}

}  // namespace rex::arch
