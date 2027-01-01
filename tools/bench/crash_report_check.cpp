// Crashes on purpose, to check that the report says where.
//   crash_report_check FILE read|call|throw|none|handled
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <rex/crash_report.h>
#include <rex/exception_handler.h>

#define NOINLINE __attribute__((noinline))

NOINLINE int GuestFunction(volatile int* address) {
  int value = *address;
  return value + 1;
}
NOINLINE int Caller(volatile int* address) {
  int value = GuestFunction(address);
  std::printf("%d\n", value);
  return value;
}
NOINLINE void Throw() { throw std::runtime_error("the reason"); }

static volatile int g_value = 41;

int main(int argc, char** argv) {
  if (argc < 3)
    return 2;
  rex::arch::EnableCrashReports(argv[1], [](uint64_t address, uint32_t& guest, uint32_t& offset) {
    const uint64_t function = reinterpret_cast<uint64_t>(&GuestFunction);
    guest = 0x82001234;
    offset = uint32_t(address - function);
    return address >= function && address - function < 16;
  });
  const bool handle = !std::strcmp(argv[2], "handled");
  // Like the game's memory-mapped registers: a handler that takes some faults.
  rex::arch::ExceptionHandler::Install(
      [](rex::arch::Exception* exception, void* data) {
        if (!*static_cast<const bool*>(data))
          return false;
        // Skips the 2-byte load at the start of GuestFunction.
        exception->set_resume_pc(exception->pc() + 2);
        return true;
      },
      const_cast<bool*>(&handle));
  if (!std::strcmp(argv[2], "read") || handle)
    Caller(reinterpret_cast<volatile int*>(uintptr_t(0x1230)));
  if (!std::strcmp(argv[2], "call")) {
    void (*volatile nowhere)() = nullptr;
    nowhere();
  }
  if (!std::strcmp(argv[2], "throw"))
    Throw();
  Caller(&g_value);
  std::puts("No crash");
  return 0;
}
