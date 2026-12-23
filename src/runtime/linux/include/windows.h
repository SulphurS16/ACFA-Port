// Linux: the Win32 types from DXVK native's windows.h, and the few kernel32 calls and constants
// the shared runtime files use, over POSIX.
#pragma once
#include_next <windows.h>

#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <strings.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <string>

// The performance counter counts nanoseconds of CLOCK_MONOTONIC.
inline BOOL QueryPerformanceFrequency(LARGE_INTEGER* f) {
  f->QuadPart = 1000000000;
  return TRUE;
}
inline BOOL QueryPerformanceCounter(LARGE_INTEGER* c) {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  c->QuadPart = LONGLONG(t.tv_sec) * 1000000000 + t.tv_nsec;
  return TRUE;
}

inline BOOL SwitchToThread() { return sched_yield() == 0; }

inline void Sleep(DWORD ms) {
  if (!ms) {
    sched_yield();
    return;
  }
  timespec t{time_t(ms / 1000), long(ms % 1000) * 1000000};
  while (nanosleep(&t, &t) != 0 && errno == EINTR) {
  }
}

inline DWORD GetCurrentThreadId() { return DWORD(gettid()); }

typedef uint64_t ULONG64;

// Thread handles are pthread_t values; GetCurrentThread() is the calling thread, as on Windows.
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x00010000
#define THREAD_SUSPEND_RESUME 0x0002
#define THREAD_GET_CONTEXT 0x0008
#define THREAD_QUERY_INFORMATION 0x0040
#define THREAD_QUERY_LIMITED_INFORMATION 0x0800
typedef DWORD (*LPTHREAD_START_ROUTINE)(LPVOID);

inline HANDLE GetCurrentThread() { return reinterpret_cast<HANDLE>(intptr_t(-2)); }
inline pthread_t native_thread(HANDLE h) { return h == GetCurrentThread() ? pthread_self() : pthread_t(h); }

// The stack is reserved, not committed (STACK_SIZE_PARAM_IS_A_RESERVATION): pthread stacks are
// mapped lazily on Linux.
inline HANDLE CreateThread(void*, SIZE_T stack_size, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD, LPDWORD tid) {
  struct Start {
    LPTHREAD_START_ROUTINE fn;
    LPVOID arg;
  };
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  if (stack_size) pthread_attr_setstacksize(&attr, stack_size);
  pthread_t t{};
  auto* start = new Start{fn, arg};
  int e = pthread_create(&t, &attr, [](void* p) -> void* {
    Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    s.fn(s.arg);
    return nullptr;
  }, start);
  pthread_attr_destroy(&attr);
  if (e) {
    delete start;
    return nullptr;
  }
  if (tid) *tid = 0;  // not known to the creator on Linux
  return reinterpret_cast<HANDLE>(t);
}
// A thread handle of the calling thread only (Linux has no handles to open).
inline HANDLE OpenThread(DWORD, BOOL, DWORD tid) {
  if (tid != DWORD(gettid())) std::abort();
  return reinterpret_cast<HANDLE>(pthread_self());
}
// Waits for a thread to end (thread handles only).
inline DWORD WaitForSingleObject(HANDLE thread, DWORD ms) {
  if (ms != INFINITE) std::abort();
  return pthread_join(native_thread(thread), nullptr) == 0 ? 0 : 0xFFFFFFFF;
}
inline BOOL CloseHandle(HANDLE) { return TRUE; }  // pthread_join released the thread

// Thread names: Linux keeps 15 bytes.
inline HRESULT SetThreadDescription(HANDLE thread, const wchar_t* name) {
  std::string n;
  for (; *name && n.size() < 15; ++name) n += char(*name < 0x80 ? *name : '?');
  return pthread_setname_np(native_thread(thread), n.c_str()) == 0 ? S_OK : E_FAIL;
}

// The CPU time a thread ran, in TSC cycles as on Windows: its CPU clock scaled by the TSC rate
// measured since the first call.
inline BOOL QueryThreadCycleTime(HANDLE thread, ULONG64* cycles) {
  static const struct {
    uint64_t tsc;
    timespec t;
  } start = [] {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return decltype(start){__builtin_ia32_rdtsc(), t};
  }();
  clockid_t clock{};
  timespec cpu{}, now{};
  if (pthread_getcpuclockid(native_thread(thread), &clock) != 0 || clock_gettime(clock, &cpu) != 0) return FALSE;
  clock_gettime(CLOCK_MONOTONIC, &now);
  double wall_ns = double(now.tv_sec - start.t.tv_sec) * 1e9 + double(now.tv_nsec - start.t.tv_nsec);
  double tsc_per_ns = wall_ns > 0 ? double(__builtin_ia32_rdtsc() - start.tsc) / wall_ns : 0;
  *cycles = ULONG64((double(cpu.tv_sec) * 1e9 + double(cpu.tv_nsec)) * tsc_per_ns);
  return TRUE;
}

inline HANDLE GetCurrentProcess() { return reinterpret_cast<HANDLE>(intptr_t(-1)); }
// Ends the process at once, as ExitProcess / TerminateProcess (no static destructors).
[[noreturn]] inline void ExitProcess(UINT code) { _exit(int(code)); }
inline BOOL TerminateProcess(HANDLE process, UINT code) {
  if (process != GetCurrentProcess()) std::abort();
  _exit(int(code));
}

// WaitOnAddress / WakeByAddressAll on 32-bit values: futexes.
inline BOOL WaitOnAddress(volatile void* address, void* compare, SIZE_T size, DWORD ms) {
  if (size != 4) std::abort();
  timespec t{time_t(ms / 1000), long(ms % 1000) * 1000000};
  long r = syscall(SYS_futex, address, FUTEX_WAIT_PRIVATE, *static_cast<const uint32_t*>(compare), ms == INFINITE ? nullptr : &t,
                   nullptr, 0);
  return r == 0 || errno != ETIMEDOUT;
}
inline void WakeByAddressAll(void* address) { syscall(SYS_futex, address, FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0); }

// Virtual-key codes (winuser.h): the key vocabulary of the bindings, PC SETTINGS and the dialogs.
#define VK_BACK 0x08
#define VK_TAB 0x09
#define VK_RETURN 0x0D
#define VK_SHIFT 0x10
#define VK_CONTROL 0x11
#define VK_MENU 0x12
#define VK_CAPITAL 0x14
#define VK_ESCAPE 0x1B
#define VK_SPACE 0x20
#define VK_PRIOR 0x21
#define VK_NEXT 0x22
#define VK_END 0x23
#define VK_HOME 0x24
#define VK_LEFT 0x25
#define VK_UP 0x26
#define VK_RIGHT 0x27
#define VK_DOWN 0x28
#define VK_INSERT 0x2D
#define VK_DELETE 0x2E
#define VK_NUMPAD0 0x60
#define VK_NUMPAD9 0x69
#define VK_MULTIPLY 0x6A
#define VK_ADD 0x6B
#define VK_SUBTRACT 0x6D
#define VK_DECIMAL 0x6E
#define VK_DIVIDE 0x6F
#define VK_F1 0x70
#define VK_F10 0x79
#define VK_F11 0x7A
#define VK_F24 0x87
#define VK_OEM_1 0xBA
#define VK_OEM_PLUS 0xBB
#define VK_OEM_COMMA 0xBC
#define VK_OEM_MINUS 0xBD
#define VK_OEM_PERIOD 0xBE
#define VK_OEM_2 0xBF
#define VK_OEM_3 0xC0
#define VK_OEM_4 0xDB
#define VK_OEM_5 0xDC
#define VK_OEM_6 0xDD
#define VK_OEM_7 0xDE

// RAWMOUSE usButtonFlags: the wheel turned (usButtonData holds the distance).
#define RI_MOUSE_WHEEL 0x0400
#define WHEEL_DELTA 120
// Windows' default double-click time (the desktop's own setting is not available here).
inline UINT GetDoubleClickTime() { return 500; }

// System time in 100 ns units since 1601-01-01 (UTC).
typedef struct _FILETIME {
  DWORD dwLowDateTime;
  DWORD dwHighDateTime;
} FILETIME;
inline void GetSystemTimePreciseAsFileTime(FILETIME* ft) {
  timespec t{};
  clock_gettime(CLOCK_REALTIME, &t);
  uint64_t v = uint64_t(t.tv_sec) * 10000000 + uint64_t(t.tv_nsec) / 100 + 116444736000000000ull;
  ft->dwLowDateTime = DWORD(v);
  ft->dwHighDateTime = DWORD(v >> 32);
}

// The local time zone (the fields the runtime reads): Bias is the standard offset west of UTC in
// minutes, DaylightBias what daylight saving time adds to it.
#define TIME_ZONE_ID_STANDARD 1
#define TIME_ZONE_ID_DAYLIGHT 2
typedef struct _TIME_ZONE_INFORMATION {
  LONG Bias;
  LONG StandardBias;
  LONG DaylightBias;
} TIME_ZONE_INFORMATION;
inline DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION* tzi) {
  tzset();
  time_t now = time(nullptr);
  tm local{};
  localtime_r(&now, &local);
  tzi->Bias = LONG(timezone / 60);
  tzi->StandardBias = 0;
  tzi->DaylightBias = local.tm_isdst > 0 ? LONG(-local.tm_gmtoff / 60) - tzi->Bias : daylight ? -60 : 0;
  return local.tm_isdst > 0 ? TIME_ZONE_ID_DAYLIGHT : TIME_ZONE_ID_STANDARD;
}

// C runtime names.
#define _stricmp strcasecmp
inline int localtime_s(tm* out, const time_t* t) { return localtime_r(t, out) ? 0 : EINVAL; }
inline int gmtime_s(tm* out, const time_t* t) { return gmtime_r(t, out) ? 0 : EINVAL; }
