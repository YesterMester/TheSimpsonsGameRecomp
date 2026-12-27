#pragma once
/**
 * @file        rex/crash_report.h
 * @brief       A small text file that says where the game crashed
 *
 * It has the kind of the crash and the call stack: for every frame the module
 * and offset, and for recompiled code the guest function. Nothing personal,
 * such as folder names, memory contents or settings, goes in.
 */

#include <cstdint>
#include <filesystem>

namespace rex::arch {

/// Finds the guest function that a host code address belongs to.
using CrashGuestLookup = bool (*)(uint64_t host_address, uint32_t& guest_function,
                                  uint32_t& offset);

/// Crashes from now on write `path` (created only then) and the error output.
void EnableCrashReports(const std::filesystem::path& path, CrashGuestLookup lookup);

/// Writes the report of the first crash. `context` is the CONTEXT on Windows
/// and the ucontext_t elsewhere, or null for the current call stack.
void WriteCrashReport(const char* what, const uint64_t* fault_address, void* context);

}  // namespace rex::arch
