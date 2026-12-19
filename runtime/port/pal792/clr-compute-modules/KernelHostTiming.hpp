#pragma once

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <windows.h>

namespace Pal792Clr {
class KernelHostTiming final {
 public:
  using Clock = std::chrono::steady_clock;

  // Read the opt-in once, on the first validated launch. A positive EVERY overrides 64.
  static KernelHostTiming* Get() noexcept {
    static KernelHostTiming* const active = []() noexcept -> KernelHostTiming* {
      char flag[2]{};
      if (GetEnvironmentVariableA("STRATA_PAL792_KERNEL_HOST_TIMING", flag, sizeof(flag)) != 1 ||
          flag[0] != '1') return nullptr;
      static KernelHostTiming timing;
      timing.every_ = 64;
      char text[16];
      const DWORD length = GetEnvironmentVariableA("STRATA_PAL792_KERNEL_HOST_TIMING_EVERY", text, sizeof(text));
      if (length && length < sizeof(text)) {
        uint32_t value{};
        const auto parsed = std::from_chars(text, text + length, value);
        if (parsed.ec == std::errc{} && parsed.ptr == text + length && value) timing.every_ = value;
      }
      return &timing;
    }();
    return active;
  }

  // The caller's per-kernel slot is read and written only under lock_. Equal symbols from
  // separate program objects share totals on the same adapter. All timings are cumulative.
  void Record(size_t& slot, uint32_t gpu, std::string_view symbol, Clock::time_point begin,
              Clock::time_point end, int status) noexcept {
    const auto ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
    Totals totals;
    uint64_t dropped = 0;
    bool slow = false;
    {
      std::lock_guard guard(lock_);
      if (!slot) slot = FindOrAdd(gpu, symbol);
      if (slot == Overflow) {
        dropped = ++dropped_;
        if (dropped != 1 && dropped % every_ != 0) return;
      } else {
        auto& entry = entries_[slot - 1];
        auto& stats = entry.totals;
        ++stats.calls;
        stats.total_ns += ns;
        if (ns > stats.max_ns) stats.max_ns = ns;
        if (status) ++stats.failures;
        slow = ns >= 10'000'000 && slow_samples_ < 8;
        if (slow) ++slow_samples_;
        if (stats.calls != 1 && stats.calls % every_ != 0 && !slow &&
            end - entry.last_report < std::chrono::seconds(1)) return;
        if (entry.last_report < end) entry.last_report = end;
        totals = stats;
        symbol = entry.symbol;
      }
    }
    if (dropped) {
      std::fprintf(stderr, "PAL792_KERNEL_HOST dropped_calls=%llu reason=symbol_capacity\n", dropped);
    } else {
      constexpr double ns_per_ms = 1'000'000.;
      const double total_ms = static_cast<double>(totals.total_ns) / ns_per_ms;
      std::fprintf(stderr, "PAL792_KERNEL_HOST gpu=%u calls=%llu total_ms=%.6f mean_ms=%.6f max_ms=%.6f "
                           "last_ms=%.6f failures=%llu status=%d slow_sample=%u symbol=%s\n",
                   gpu, totals.calls, total_ms, total_ms / static_cast<double>(totals.calls),
                   static_cast<double>(totals.max_ns) / ns_per_ms, static_cast<double>(ns) / ns_per_ms,
                   totals.failures, status, slow ? 1u : 0u, symbol.data());
    }
    std::fflush(stderr);
  }

 private:
  struct Lock {
    SRWLOCK native = SRWLOCK_INIT;
    void lock() noexcept { AcquireSRWLockExclusive(&native); }
    void unlock() noexcept { ReleaseSRWLockExclusive(&native); }
  };
  struct Totals { uint64_t calls{}, total_ns{}, max_ns{}, failures{}; };
  struct Entry { std::string_view symbol; uint32_t gpu{}; Totals totals; Clock::time_point last_report; };
  static constexpr size_t MaxGroups = 1024;
  static constexpr size_t Overflow = MaxGroups + 1;
  // Append-only DLL storage keeps symbols valid outside the lock and across module unloads.
  // No process-exit callback, heap registry or background writer needs to be torn down.
  size_t FindOrAdd(uint32_t gpu, std::string_view symbol) noexcept {
    for (size_t i = 0; i < used_; ++i) {
      if (entries_[i].gpu == gpu && entries_[i].symbol == symbol) return i + 1;
    }
    if (used_ == MaxGroups || symbol.size() >= names_.size() - name_bytes_) return Overflow;
    char* name = names_.data() + name_bytes_;
    if (!symbol.empty()) std::memcpy(name, symbol.data(), symbol.size());
    name[symbol.size()] = '\0';
    name_bytes_ += symbol.size() + 1;
    auto& entry = entries_[used_];
    entry.symbol = std::string_view(name, symbol.size());
    entry.gpu = gpu;
    return ++used_;
  }

  Lock lock_;
  std::array<Entry, MaxGroups> entries_{};
  std::array<char, 512 * 1024> names_{};
  size_t used_{}, name_bytes_{};
  uint64_t dropped_{};
  uint32_t every_{};
  unsigned slow_samples_{};
};
static_assert(std::is_trivially_destructible_v<KernelHostTiming>);

// Only the four signatures shipped in the gfx906 verifier have this argument layout.
// Join STRATA_VERIFY_FLAG_MAP(pid,gpu,flag,cpu) to PAL792_WAIT_FLAG(pid,device,flag,cpu).
// gpu on a PAL row is the physical adapter. The model's gpu is the HIP registration index.
struct WaitFlagTrace {
  enum class Op { None, Wait, IncrementSeq, StoreSeq };
  using Clock = KernelHostTiming::Clock;

  static Op Select(std::string_view name) noexcept {
    static const bool enabled = [] {
      char flag[2]{};
      return GetEnvironmentVariableA("STRATA_PAL792_WAIT_TRACE", flag, sizeof(flag)) == 1 && flag[0] == '1';
    }();
    if (!enabled) return Op::None;
    if (name == "_ZN6strata7kernels12_GLOBAL__N_119wait_flag_ge_kernelEPVKjj") return Op::Wait;
    if (name == "_ZN6strata7kernels23doorbell_publish_kernelEPKfPKiS2_iiPfPiS5_Pj" ||
        name == "_ZN6strata7kernels27doorbell_publish_res_kernelEPKfPKiS4_iiiPfPiPj") return Op::IncrementSeq;
    if (name == "_ZN6strata7kernels29doorbell_publish_value_kernelEPKfPKiS2_iiPfPiS5_Pjj") return Op::StoreSeq;
    return Op::None;
  }

  struct Word {
    uintptr_t argument{}, gpu{}, cpu{};
    const char* unavailable = "bad_signature";

    // remaining is ResolveKernelBuffer's span within the logical allocation. A pinned
    // resource may start on an earlier page, so its PAL resource offset is unsuitable here.
    static Word Resolve(uintptr_t argument, uintptr_t gpu_base, uintptr_t proven_cpu_base,
                        size_t bytes, uint64_t remaining) noexcept {
      Word w{argument, 0, 0, "bad_range"};
      if (!argument) { w.unavailable = "null_flag"; return w; }
      if (!gpu_base || !remaining || remaining > bytes) return w;
      const size_t offset = bytes - static_cast<size_t>(remaining);
      if (offset > UINTPTR_MAX - gpu_base) return w;
      w.gpu = gpu_base + offset;
      if (remaining < sizeof(uint32_t) || w.gpu > UINTPTR_MAX - (sizeof(uint32_t) - 1)) return w;
      if (!proven_cpu_base || proven_cpu_base == 1) { w.unavailable = "no_host_mapping"; return w; }
      if (offset > UINTPTR_MAX - proven_cpu_base) return w;
      const uintptr_t address = proven_cpu_base + offset;
      if (address > UINTPTR_MAX - (sizeof(uint32_t) - 1) || (argument != w.gpu && argument != address)) return w;
      if (address % alignof(uint32_t) || w.gpu % alignof(uint32_t)) { w.unavailable = "unaligned"; return w; }
      w.cpu = address;
      w.unavailable = nullptr;
      return w;
    }
  };

  struct Sample { uint32_t value{}; const char* unavailable{}; };
  static Sample Read(const Word& word) noexcept {
    if (word.unavailable) return {0, word.unavailable};
    const auto* address = reinterpret_cast<const void*>(word.cpu);
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT ||
        (info.Protect & PAGE_GUARD)) return {0, "unreadable"};
    switch (info.Protect & 0xff) {
      case PAGE_READONLY: case PAGE_READWRITE: case PAGE_WRITECOPY:
      case PAGE_EXECUTE_READ: case PAGE_EXECUTE_READWRITE: case PAGE_EXECUTE_WRITECOPY: break;
      default: return {0, "unreadable"};
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress);
    if (word.cpu < base || word.cpu - base > info.RegionSize ||
        info.RegionSize - (word.cpu - base) < sizeof(uint32_t)) return {0, "unreadable"};
    uint32_t value{};
    SIZE_T copied{};
    if (!ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &copied) || copied != sizeof(value))
      return {0, "unreadable"};
    return {value, nullptr};
  }

  Op op{Op::None};
  Word word{};
  Sample want{0, "no_target"}; // Incrementing publishers have no target scalar.

  template<class Submit, class Aggregate>
  int Measure(uint32_t gpu, uint32_t device, Submit&& submit, Aggregate&& aggregate) const {
    Sample before{};
    if (op != Op::None) before = Read(word);
    const auto begin = Clock::now();
    const int status = submit();
    const auto end = Clock::now();
    if (op != Op::None) {
      const auto after = Read(word);
      const auto ns = [](Clock::duration d) { return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count(); };
      const auto text = [](Sample sample, char (&buf)[16]) -> const char* {
        if (sample.unavailable) return "na";
        std::snprintf(buf, sizeof(buf), "%u", sample.value);
        return buf;
      };
      char w[16], a[16], b[16];
      const char* const operation = op == Op::Wait ? "wait" : (op == Op::StoreSeq ? "seq_store" : "seq_inc");
      std::fprintf(stderr, "PAL792_WAIT_FLAG pid=%lu gpu=%u device=%u op=%s arg=0x%llx flag=0x%llx cpu=0x%llx "
                           "want=%s before=%s after=%s before_state=%s after_state=%s begin_ns=%lld end_ns=%lld "
                           "elapsed_ns=%lld status=%d\n",
                   GetCurrentProcessId(), gpu, device, operation, static_cast<unsigned long long>(word.argument),
                   static_cast<unsigned long long>(word.gpu), static_cast<unsigned long long>(word.cpu),
                   text(want, w), text(before, a), text(after, b), before.unavailable ? before.unavailable : "ok",
                   after.unavailable ? after.unavailable : "ok", static_cast<long long>(ns(begin.time_since_epoch())),
                   static_cast<long long>(ns(end.time_since_epoch())), static_cast<long long>(ns(end - begin)), status);
      std::fflush(stderr);
    }
    aggregate(begin, end, status);
    return status;
  }
};
}  // namespace Pal792Clr
