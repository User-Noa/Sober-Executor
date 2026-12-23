// exec_hook.cpp — LD_PRELOAD into the Sober guest, TCP transport on 127.0.0.1:6767,
// runs submitted scripts on a fresh lua_State whose global table is borrowed from
// the client, so print/game/Instance resolve.
//
// Recipe (proven, see HOW_IT_WORKS/Local_lua_engine.md §11):
//   S = lua_newstate(alloc, NULL); luau_load(S, name, buf, len, 0); lua_resume(S, NULL, 0)
//
// Build:
//   g++ -shared -fPIC -O2 -fno-exceptions -fno-rtti -static-libstdc++ -static-libgcc
//       -o exec_hook.so exec_hook.cpp -lpthread
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <deque>
#include <atomic>
#include <vector>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <ucontext.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dirent.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/uio.h>
#include <cerrno>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include <arpa/inet.h>

// The client ships no Luau compiler, so loadstring() compiles here. The same
// sources are already linked into exec/luau_compile; the hook links them
// statically and keeps them hidden with -Wl,--exclude-libs,ALL.
#include <Luau/Compiler.h>

// UNC surface pieces that are pure codec work: hashes for crypt.hash and the
// LZ4 block format for lz4compress/lz4decompress. Both are string-in/string-out,
// so they fit the existing bridge without touching engine internals.
#include "unc_hash.h"
#include "unc_lz4.h"

// Everything the hook reads and writes lives under the Sober flatpak's data
// directory. It is resolved from $HOME at first use, so the preloaded object
// carries no user-specific path and works for any account.
static const char* app_home(void) {
    static char b[512];
    if (!b[0]) {
        const char* h = getenv("HOME");
        if (!h || !*h) h = "/tmp";
        snprintf(b, sizeof b, "%s/.var/app/org.vinegarhq.Sober", h);
    }
    return b;
}

// Returns a stable-per-call path under that directory. The pool keeps several
// live at once for expressions such as rename(a, b). It is per-thread: caller
// threads (client Lua, socket accept, log tap, reverter) all resolve paths, and
// a shared counter plus shared buffers let one thread overwrite another's path
// between sp() and the fopen() that consumes it.
static const char* sp(const char* rel) {
    static thread_local char pool[16][1024];
    static thread_local unsigned n = 0;
    char* out = pool[n++ % 16];
    snprintf(out, sizeof pool[0], "%s/%s", app_home(), rel);
    return out;
}

// ------------------------------------------------------------------ logging
static int g_logfd = -1;
static pthread_mutex_t g_logmu = PTHREAD_MUTEX_INITIALIZER;
#define LOGP sp("scratch/exec_hook.log")
#define MODEP sp("scratch/hook_mode")
#define PROFDIR sp("scratch/profiles")
#define SHIMPATH sp("scratch/shim.luac")

// Debug bisect switch, a single digit in the scratch dir. Bit 0 = patch
// luau_load, bit 1 = patch luau_execute, bit 2 = patch the parser probe,
// bit 3 = serve the port. Default when the file is absent: exec + port (10).
// Jobs are pumped from on_exec, i.e. on the client's own Lua thread; the
// socket thread only queues them.
static int hook_mode() {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, MODEP, O_RDONLY, 0);
    if (fd < 0) return 10;   // 2 exec | 8 port
    char buf[8] = {0};
    ssize_t n = (ssize_t)syscall(SYS_read, fd, buf, sizeof buf - 1);
    syscall(SYS_close, fd);
    // An empty or unreadable mode file must behave like an absent one. The old
    // 105 sentinel set bit 0x40, which parks the watcher in its idle loop and
    // never finds the guest.
    if (n <= 0) return 10;
    int v = -1;
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] < '0' || buf[i] > '9') break;
        if (v < 0) v = 0;
        v = v * 10 + (buf[i] - '0');
    }
    return v < 0 ? 10 : v;
}

static void emit(const char* fmt, ...) {
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    // vsnprintf returns the length the message wants, not the length it wrote.
    // Writing that count would read past `b` and spill stack bytes into the
    // log file; clamp to the bytes that actually fit.
    if ((size_t)n >= sizeof b) n = (int)sizeof b - 1;
    pthread_mutex_lock(&g_logmu);
    if (g_logfd >= 0) (void)syscall(SYS_write, g_logfd, b, (size_t)n);
    pthread_mutex_unlock(&g_logmu);
}

static void* log_tap(void*);   // console mirror, defined with the console tap
static int g_con_fd = -1;      // exec_console.log, written by the tap and by job notes
static pthread_mutex_t g_con_mu = PTHREAD_MUTEX_INITIALIZER;

// Job boundaries in the same file as the messages, so a session can be read
// back without cross-referencing exec_hook.log.
static void console_note(const char* fmt, ...) {
    if (g_con_fd < 0) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof b) n = (int)sizeof b - 1;   // same clamp as emit()
    pthread_mutex_lock(&g_con_mu);
    (void)syscall(SYS_write, g_con_fd, b, (size_t)n);
    pthread_mutex_unlock(&g_con_mu);
}

// ------------------------------------------------------------------ profile
// Everything build-specific is resolved by tools/aob/aob_dump.py and written to
// exec/profiles/<build-id>.ini, then copied to scratch/profiles/. The hook
// refuses to patch without a profile for the mapped build.
struct Profile {
    uintptr_t luau_load = 0;
    uintptr_t lua_resume = 0;
    uintptr_t lua_newthread = 0;
    uintptr_t lua_newstate = 0;
    uintptr_t luau_execute = 0;
    uintptr_t allocator = 0;
    uintptr_t dispatch_table = 0;
    uintptr_t pushlstring = 0;   // lua_pushlstring, needed by the native bridge
};
static Profile g_prof;

// Client scripts loaded by the engine (captured at luau_load entry). Raw
// client bytecode is kept keyed by the chunk name the engine passed in.
static pthread_mutex_t g_bc_mu = PTHREAD_MUTEX_INITIALIZER;
static std::deque<std::pair<std::string, std::string>> g_bc_cache;
static size_t g_bc_bytes = 0;
static int g_bc_logs = 0;
#define BC_CACHE_MAX_ENTRIES 512u
#define BC_CACHE_MAX_BYTES   (128u << 20)
#define BC_ONE_MAX_BYTES     (16u << 20)

static bool bc_name_match(const std::string& name, const std::string& q) {
    if (q.empty()) return false;
    if (name == q) return true;
    std::string n = name;
    if (!n.empty() && n[0] == '=') n.erase(0, 1);
    std::string qq = q;
    if (!qq.empty() && qq[0] == '=') qq.erase(0, 1);
    if (n == qq) return true;
    if (n.size() > qq.size()) {
        size_t off = n.size() - qq.size();
        if (n.compare(off, qq.size(), qq) == 0) {
            char c = n[off - 1];
            if (c == '.' || c == '/' || c == ':' || c == '=') return true;
        }
    }
    return false;
}

static bool bc_lookup(const std::string& q, std::string& out, std::string& found_name) {
    bool ok = false;
    pthread_mutex_lock(&g_bc_mu);
    // newest first; exact chunk-name match preferred over suffix matches
    for (auto it = g_bc_cache.rbegin(); it != g_bc_cache.rend(); ++it) {
        if (it->first == q) { out = it->second; found_name = it->first; ok = true; break; }
    }
    if (!ok) {
        for (auto it = g_bc_cache.rbegin(); it != g_bc_cache.rend(); ++it) {
            if (bc_name_match(it->first, q)) { out = it->second; found_name = it->first; ok = true; break; }
        }
    }
    pthread_mutex_unlock(&g_bc_mu);
    return ok;
}

static size_t L_TOP = 0;
static size_t L_STACK = 0;
static size_t L_STACK_LAST = 0x60;   // stack_last; profile key l_stack_last
static size_t L_BASE = 0;
static size_t L_GLOBAL = 0;
static size_t L_GT = 0;   // globals table; luaE_newthread copies it
static size_t L_CI = 0;        // current CallInfo
static size_t L_BASE_CI = 0;   // CallInfo array start
static size_t L_END_CI = 0;    // one past the CallInfo array
static size_t L_SIZE_CI = 0;   // number of CallInfo entries
static size_t L_CAPS = 0;     // Roblox sandbox capability mask (unset until mapped)

constexpr size_t   TV_TAG   = 0x0c;
constexpr size_t   TS_LEN   = 0x14;
constexpr size_t   TS_DATA  = 0x18;
constexpr uint32_t LUA_TSTRING = 5;
constexpr uint32_t LUA_TTABLE  = 6;
constexpr uint32_t LUA_TFUNCTION = 7;

static constexpr size_t steal_load_default = 17;
static constexpr size_t steal_execute = 20;
// lua_resume's prologue: 55 | 48 89 E5 | 41 57 | 41 56 | 53 | 50 | 41 89 D6 |
// 48 89 FB (16 bytes) then `e8 rel32`. Stopping at 16 keeps the copying
// trampoline away from the rel32 call, whose target is position-dependent.
static constexpr size_t steal_resume = 16;

static uintptr_t g_base = 0;
static struct sigaction g_app_sa;      // SIGSEGV/SIGBUS handler the client installs
static int g_app_sa_valid = 0;
static void on_tr(int sig, siginfo_t* si, void* ucv);
static volatile int g_pump_active = 0;   // set while a job is being pumped
static uintptr_t g_guard_site = 0;   // imm32 inside the bytecode size check
static uintptr_t g_guard_page = 0;   // anonymous copy of that page, ours to edit
static int       g_guard_wide = 0;
static bool set_guard_wide(bool wide);
static void write_text(uintptr_t dst, const void* src, size_t n);
static uint64_t   g_shim_env = 0;   // table returned by the shim, set by run_shim
extern "C" uint64_t g_cap_args[6];
extern "C" uint64_t g_cap_ra;
extern "C" int g_cap_flag;
// Guest text is written through the page's writable alias (see write_text).
// mprotect cannot be used: Sober refuses any protection change on the image.
static void patch_byte(uintptr_t t, uint8_t v) {
    write_text(t, &v, 1);
}

static uintptr_t g_gate_base = 0;
static int g_gate_on = 0;
static volatile int g_gate_want = 0;   // arm gates with each pulse
// Capability gate addresses, resolved per-build by tools/aob/aob_dump.py into
// the profile. No code addresses are baked into the hook for this surface.
static uintptr_t g_cap_raise = 0;
static uintptr_t g_cap_gate_inst = 0;
static uintptr_t g_cap_gate_parallel = 0;
static uintptr_t g_cap_gate_vm = 0;
static uintptr_t g_cap_method_b1 = 0;
static uintptr_t g_cap_method_b2 = 0;
static uint8_t g_gate_b1_orig[6] = {0};
static uint8_t g_gate_b2_orig[2] = {0};
static int g_gate_orig_saved = 0;

static void patch_bytes(uintptr_t t, const uint8_t* v, size_t n) {
    write_text(t, v, n);
}

// Force a 6-byte conditional branch into an unconditional jump, padding the
// leftover byte with a nop. Keeps instruction boundaries intact.
static void patch_jmp6(uintptr_t at, uintptr_t dest) {
    uint8_t code[6];
    uint32_t rel = (uint32_t)(dest - (at + 5));
    code[0] = 0xE9;
    code[1] = (uint8_t)(rel);
    code[2] = (uint8_t)(rel >> 8);
    code[3] = (uint8_t)(rel >> 16);
    code[4] = (uint8_t)(rel >> 24);
    code[5] = 0x90;
    patch_bytes(at, code, 6);
}

// Roblox capability gates. All four entry points are void on the allowed
// path, so turning each into a bare `ret` makes every caller continue on the
// allow path. The Instance method dispatcher is not a gate-only function; its
// two capability branches are redirected to their allowed continuations.
static void set_gate(int on) {
    if (!g_gate_base) return;
    if (on == g_gate_on) return;
    uintptr_t rets[4] = {g_cap_raise ? g_gate_base + g_cap_raise : 0,
                         g_cap_gate_inst ? g_gate_base + g_cap_gate_inst : 0,
                         g_cap_gate_parallel ? g_gate_base + g_cap_gate_parallel : 0,
                         g_cap_gate_vm ? g_gate_base + g_cap_gate_vm : 0};
    uintptr_t b1 = g_cap_method_b1 ? g_gate_base + g_cap_method_b1 : 0;
    uintptr_t b2 = g_cap_method_b2 ? g_gate_base + g_cap_method_b2 : 0;
    if (on) {
        for (uintptr_t a : rets) {
            if (!a) continue;
            if (*(const unsigned char*)a == 0x55) patch_byte(a, 0xC3);
        }
        if (b1 && !g_gate_orig_saved) {
            unsigned char* b = (unsigned char*)b1;
            if (b[0] == 0x0F && b[1] == 0x84) {
                memcpy(g_gate_b1_orig, b, 6);
                int32_t rel = 0;
                memcpy(&rel, b + 2, 4);
                uintptr_t dest = b1 + 6 + (intptr_t)rel;
                uint8_t jmp[6] = {0xE9, 0, 0, 0, 0, 0x90};
                uint32_t nrel = (uint32_t)(dest - (b1 + 5));
                memcpy(jmp + 1, &nrel, 4);
                patch_bytes(b1, jmp, 6);
            }
        }
        if (b2 && !g_gate_orig_saved) {
            unsigned char* b = (unsigned char*)b2;
            if (b[0] == 0x74) {
                memcpy(g_gate_b2_orig, b, 2);
                patch_byte(b2, 0xEB);
            }
        }
        g_gate_orig_saved = 1;
    } else {
        for (uintptr_t a : rets)
            if (a && *(const unsigned char*)a == 0xC3) patch_byte(a, 0x55);
        if (g_gate_orig_saved && b1 && g_gate_b1_orig[0])
            patch_bytes(b1, g_gate_b1_orig, 6);
        if (g_gate_orig_saved && b2 && g_gate_b2_orig[0])
            patch_bytes(b2, g_gate_b2_orig, 2);
        g_gate_orig_saved = 0;
    }
    g_gate_on = on;
    emit("GATE %s sites=%d\n", on ? "on" : "off",
         (g_cap_raise ? 1 : 0) + (g_cap_gate_inst ? 1 : 0) +
         (g_cap_gate_parallel ? 1 : 0) + (g_cap_gate_vm ? 1 : 0) +
         (g_cap_method_b1 ? 1 : 0) + (g_cap_method_b2 ? 1 : 0));
}

static void* p_load = nullptr;
static void* p_resume = nullptr;
static void* p_newstate = nullptr;
static void* p_newthread = nullptr;
static void* p_alloc = nullptr;
// Referenced from the naked asm below, so it must have C linkage and default
// visibility: the compiler cannot see the asm's use of the symbol.
extern "C" {
__attribute__((visibility("hidden"))) void* g_load_tramp = nullptr;
__attribute__((visibility("hidden"))) void* g_exec_tramp = nullptr;
__attribute__((visibility("hidden"))) void* g_resume_tramp = nullptr;
__attribute__((visibility("hidden"))) void* g_probe_tramp = nullptr;
}


static thread_local volatile void* g_cur_L = nullptr;   // state currently inside lua_resume
static volatile uint64_t g_ref_global = 0;
static void* g_client_L = nullptr;   // last client state seen by the hooks
static void* g_load_L = nullptr;     // state seen at the first script load
static volatile uint64_t g_closure = 0;   // running closure, captured in on_exec
static volatile uint64_t g_load_closure = 0;   // closure pushed by the client's loader
static volatile uint64_t g_env = 0;            // client's globals table
static uint64_t g_cand[3] = {0, 0, 0};         // candidate closures from the stack
static int g_cand_count = 0;

// return 1 — used only to make the loader push a fresh closure so its env field
// can be read; never executed.
static const unsigned char kEnvProbe[] = {
0x0e, 0x03, 0x00, 0x00, 0x01, 0x23, 0x01, 0x00, 0x00, 0x01, 0x0a, 0x00, 0x03, 0x41, 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x16, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x18, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
static volatile int g_have_state = 0;


// ------------------------------------------------------------------ helpers
static inline uint64_t rd64(const void* p) {
    uint64_t v = 0;
    memcpy(&v, p, 8);
    return v;
}
static inline void wr64(void* p, uint64_t v) { memcpy(p, &v, 8); }

static bool read_full(int fd, void* buf, size_t n) {
    char* p = (char*)buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;   // a client signal, not a peer loss
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}
// Only ever used for the job socket (send_frame). send() with MSG_NOSIGNAL
// keeps a peer that closed mid-reply from raising SIGPIPE, whose default action
// would terminate the whole client process.
static bool write_full(int fd, const void* buf, size_t n) {
    const char* p = (const char*)buf;
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}
static bool send_frame(int fd, const std::string& s) {
    uint32_t n = (uint32_t)s.size();
    return write_full(fd, &n, 4) && (n == 0 || write_full(fd, s.data(), n));
}

// ------------------------------------------------------------------ fault rig
// The client runs Luau on several threads (parallel execution), so both jump
// targets are per-thread. A shared one lets one thread longjmp into another
// thread's frame, which kills the process.
static thread_local sigjmp_buf g_jb;
static thread_local volatile sig_atomic_t g_guard = 0;
static thread_local sigjmp_buf g_probe_jb;
static thread_local volatile sig_atomic_t g_probe_guard = 0;

static const int kGuardSigs[5] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE};
static struct sigaction g_prev_sa[5];
static bool g_prev_valid = false;
static thread_local bool g_guard_armed = false;
static thread_local stack_t g_prev_ss;
static thread_local bool g_ss_saved = false;

static void on_sig(int sig, siginfo_t* si, void* ucv) {
    if (g_probe_guard) {
        g_probe_guard = 0;
        siglongjmp(g_probe_jb, 1);
    }
    if (!g_guard) {
        // Not our call: put the client's handler back and replay the signal.
        for (int i = 0; i < 5; i++)
            if (kGuardSigs[i] == sig) sigaction(sig, &g_prev_sa[i], nullptr);
        raise(sig);
        return;
    }
    g_guard = 0;
    ucontext_t* uc = (ucontext_t*)ucv;
    uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    emit("FAULT sig=%d addr=0x%llx rip=0x%llx guest+0x%llx\n", sig,
         (unsigned long long)(uintptr_t)si->si_addr, (unsigned long long)rip,
         (unsigned long long)(g_base && rip >= g_base ? rip - g_base : 0));
    {
        // The interpreter dispatches via `jmp qword ptr [table + opcode*8]`.
        // Capturing rdi at the fault names the real table modulo the index.
        uint64_t rdi = (uint64_t)uc->uc_mcontext.gregs[REG_RDI];
        uint64_t rdx = (uint64_t)uc->uc_mcontext.gregs[REG_RDX];
        emit("FAULT rdi=0x%llx (guest+0x%llx) rdx=0x%llx (guest+0x%llx)\n",
             (unsigned long long)rdi,
             (unsigned long long)(g_base && rdi >= g_base ? rdi - g_base : 0),
             (unsigned long long)rdx,
             (unsigned long long)(g_base && rdx >= g_base ? rdx - g_base : 0));
    }
    {
        // CallInfo is at L+0x30, stride 0x30, savedpc at +0x20.
        void* L = (void*)g_cur_L;
        if (L) {
            uint64_t ci = 0;
            memcpy(&ci, (char*)L + 0x30, 8);
            if (ci) {
                uint64_t pc = 0;
                memcpy(&pc, (void*)(ci + 0x20), 8);
                uint32_t insn = 0;
                if (pc) memcpy(&insn, (void*)pc, 4);
                emit("FAULT pc=0x%llx (guest+0x%llx) insn=0x%08x opcode=0x%02x\n",
                     (unsigned long long)pc,
                     (unsigned long long)(g_base && pc >= g_base ? pc - g_base : 0),
                     insn, insn & 0xff);
            }
        }
    }
    if (g_base && g_prof.dispatch_table) {
        const uint64_t* tbl = (const uint64_t*)(g_base + g_prof.dispatch_table);
        static char b2[1200];
        int o = snprintf(b2, sizeof b2, "FAULT table:");
        int nz = 0;
        for (int i = 0; i < 256 && o < (int)sizeof b2 - 8; i++) {
            if (tbl[i]) {
                o += snprintf(b2 + o, sizeof b2 - o, " %02x", i);
                nz++;
            }
        }
        emit("%s\nFAULT table_populated=%d\n", b2, nz);
    }
    siglongjmp(g_jb, 1);
}
// Only take over the fault signals while our own guest calls are in flight:
// the client installs its own handlers (JIT guard pages, crash reporting) and
// must get them back untouched the rest of the time.
static void guard_push() {
    static char altbuf[65536];
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_sp = altbuf;
    ss.ss_size = sizeof altbuf;
    if (!g_ss_saved) {
        sigaltstack(nullptr, &g_prev_ss);
        g_ss_saved = true;
    }
    sigaltstack(&ss, nullptr);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sig;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < 5; i++) {
        struct sigaction old;
        sigaction(kGuardSigs[i], &sa, &old);
        if (!g_prev_valid) g_prev_sa[i] = old;
    }
    g_prev_valid = true;
    g_guard_armed = true;
}

static void guard_pop() {
    if (!g_guard_armed) return;
    for (int i = 0; i < 5; i++) sigaction(kGuardSigs[i], &g_prev_sa[i], nullptr);
    g_guard_armed = false;
    if (g_ss_saved) {
        sigaltstack(&g_prev_ss, nullptr);
        g_ss_saved = false;
    }
}

// ------------------------------------------------------------------ queue
struct Pending {
    uint32_t id;
    std::string src;
};
struct Result {
    uint32_t id;
    bool ok;
    std::string text;
};

static std::deque<Pending> g_pending;
static std::deque<Result> g_done;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static uint32_t g_next_id = 1;
static std::atomic<int> g_job_ready{0};
static std::atomic<int> g_pumping{0};
// The client runs more than one Luau VM (app/core scripts and the game share
// nothing). getgenv() is per VM, so a job that lands on the other VM sees an
// empty environment: IY_LOADED nil, execCmd nil, no window belonging to it.
// Pin execution to the first VM that carries a non-zero capability mask -- the
// game VM -- and refuse to pump or resume anywhere else.
static std::atomic<uint64_t> g_vm_pin{0};
static std::atomic<unsigned long> g_pin_miss{0};   // ticks seen from other VMs while a job waits

static void publish(uint32_t id, bool ok, const std::string& text) {
    pthread_mutex_lock(&g_mu);
    g_done.push_back(Result{id, ok, text});
    // serve() handles one job at a time, so at most one result is live. Extra
    // entries are replies to jobs whose 15 s wait already expired; without a
    // bound a stuck client thread would grow this deque for the process life.
    while (g_done.size() > 32) g_done.pop_front();
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}
static bool take_result(uint32_t id, Result& out, int timeout_ms) {
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec += 1;
        dl.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g_mu);
    for (;;) {
        for (auto it = g_done.begin(); it != g_done.end(); ++it) {
            if (it->id == id) {
                out = *it;
                g_done.erase(it);
                pthread_mutex_unlock(&g_mu);
                return true;
            }
        }
        if (pthread_cond_timedwait(&g_cv, &g_mu, &dl) != 0) {
            pthread_mutex_unlock(&g_mu);
            return false;
        }
    }
}


static std::string remap_to_wire(std::string& buf);
static std::string read_error(void* L);

// Speculative reads (structure probing) run under their own guard so a bad
// pointer abandons the probe instead of killing the client thread.
static bool safe_rd64(uint64_t addr, uint64_t* out) {
    if (sigsetjmp(g_probe_jb, 1) != 0) {
        g_probe_guard = 0;
        return false;
    }
    g_probe_guard = 1;
    memcpy(out, (void*)addr, 8);
    g_probe_guard = 0;
    return true;
}

// ------------------------------------------------------------------ globals
// The chunk needs the client's globals table as its environment. Roblox stores
// it in the closure the loader pushes, but the field is not documented for this
// build, so it is found by trying the closure's pointer fields as environments
// and keeping the one where `print` resolves. The check chunk is compiled at
// -O0, so a wrong candidate only performs reads.
static std::string remap_to_wire(std::string& buf);

// if print == nil then error("noenv") end
static const unsigned char kCalibChunk[] = {
0x0e, 0x03, 0x03, 0x05, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x05, 0x65, 0x72, 0x72, 0x6f, 0x72, 0x05, 0x6e, 0x6f, 0x65, 0x6e, 0x76, 0x00, 0x01, 0x51, 0x02, 0x00, 0x00, 0x01, 0x0a, 0x00, 0x0b, 0x41, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x46, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x1e, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0xfe, 0x01, 0x00, 0x00, 0x00, 0x05, 0x01, 0x02, 0x00, 0x15, 0x00, 0x02, 0x01, 0x16, 0x00, 0x01, 0x00, 0x03, 0x03, 0x01, 0x03, 0x02, 0x03, 0x03, 0x00, 0x01, 0x00, 0x01, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00
};

static bool calib_ok(uint64_t table) {
    if (!p_newstate || !p_load || !p_resume) return false;
    void* S = ((void* (*)(void*, void*))p_newstate)(p_alloc, nullptr);
    if (!S) return false;
    if (g_have_state) wr64((char*)S + L_GLOBAL, g_ref_global);
    static std::string chunk;
    if (chunk.empty()) {
        chunk.assign((const char*)kCalibChunk, sizeof kCalibChunk);
        if (!remap_to_wire(chunk).empty()) return false;
    }
    uint64_t top = rd64((char*)S + L_TOP);
    if (!top) return false;
    wr64((void*)top, table);
    uint32_t tag = 7;   // LUA_TTABLE
    memcpy((void*)(top + TV_TAG), &tag, 4);
    wr64((char*)S + L_TOP, top + 16);
    if (sigsetjmp(g_jb, 1) != 0) { g_guard = 0; return false; }
    g_guard = 1;
    int st = ((int (*)(void*, const char*, const char*, size_t, int))p_load)(
        S, "@calib", chunk.data(), chunk.size(), 1);
    g_guard = 0;
    if (st != 0) return false;
    if (sigsetjmp(g_jb, 1) != 0) { g_guard = 0; return false; }
    g_guard = 1;
    g_cur_L = S;
    int r = ((int (*)(void*, void*, int))p_resume)(S, nullptr, 0);
    g_cur_L = nullptr;
    g_guard = 0;
    return r == 0;
}

[[maybe_unused]] static uint64_t resolve_globals(void) {
    if (g_env) return g_env;
    int tried = 0;
    for (int i = 0; i < g_cand_count && tried < 12; i++) {
        uint64_t cl = g_cand[i];
        for (size_t off = 0x00; off <= 0x38 && tried < 12; off += 8) {
            uint64_t v = 0;
            if (!safe_rd64(cl + off, &v)) break;
            if (!v || (v & 7) || v < 0x10000) continue;
            ++tried;
            if (!calib_ok(v)) continue;
            g_env = v;
            emit("GT globals 0x%llx at closure 0x%llx +0x%zx\n",
                 (unsigned long long)v, (unsigned long long)cl, off);
            return v;
        }
    }
    emit("GT no globals table found after %d probes\n", tried);
    return 0;
}

// ------------------------------------------------------------------ execution
static std::string read_error(void* L) {
    if (!L) return "(no state)";
    uint64_t top = rd64((char*)L + L_TOP);
    if (!top) return "(empty stack)";
    const unsigned char* tv = (const unsigned char*)(top - 16);
    uint32_t tag = 0;
    memcpy(&tag, tv + TV_TAG, 4);
    if (tag != LUA_TSTRING) {
        char b[64];
        snprintf(b, sizeof b, "(error value not a string, tag=%u)", tag);
        return b;
    }
    uint64_t ts = rd64(tv);
    if (!ts) return "(null string)";
    int32_t len = 0;
    memcpy(&len, (const void*)(ts + TS_LEN), 4);
    if (len <= 0 || len > 8192) return "(unreadable string)";
    return std::string((const char*)(ts + TS_DATA), (size_t)len);
}

struct Outcome {
    bool ok;
    std::string text;
};

// One-shot: the first time we are about to resume, the VM has installed its
// handlers. Record where each populated slot actually points, as a guest RVA.
static void dump_table_once() {
    static int done = 0;
    if (done || !g_base || !g_prof.dispatch_table) return;
    done = 1;
    const uint64_t* tbl = (const uint64_t*)(g_base + g_prof.dispatch_table);
    int n = 0;
    for (int i = 0; i < 256; i++) {
        if (!tbl[i]) continue;
        uint64_t h = tbl[i];
        emit("TBL %02x 0x%llx\n", i,
             (unsigned long long)(h >= g_base && h < g_base + 0x6000000ULL ? h - g_base
                                                                          : 0));
        n++;
    }
    emit("TBL count=%d\n", n);
}

[[maybe_unused]] static Outcome resume_top(void* S) {
    dump_table_once();
    if (sigsetjmp(g_jb, 1) != 0) return {false, "faulted in lua_resume"};
    g_guard = 1;
    g_cur_L = S;
    int r = ((int (*)(void*, void*, int))p_resume)(S, nullptr, 0);
    g_cur_L = nullptr;
    g_guard = 0;
    if (r == 0) return {true, "ok (status 0)"};
    if (r == 1) return {true, "yielded (status 1)"};
    return {false, "runtime error (status " + std::to_string(r) + "): " + read_error(S)};
}

// ------------------------------------------------------------------ bytecode
// The client dispatches on its own permuted opcode numbering, a linear map of
// the upstream enum: wire = (227*standard) & 0xff. Walking the instruction
// stream needs getOpLength()'s table because two-word instructions carry an
// auxiliary word that must not be rewritten.
static bool aux_opcode(unsigned s) {
    switch (s) {
    case 0x07: case 0x08: case 0x0c: case 0x0f: case 0x10: case 0x14:
    case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f: case 0x20:
    case 0x35: case 0x37: case 0x3a:
    case 0x42: case 0x4a: case 0x4b: case 0x3c:
    case 0x4d: case 0x4e: case 0x4f: case 0x50:
    case 0x53: case 0x54: case 0x55:
    case 0x56: case 0x57: case 0x58:
    case 0x5a: case 0x5b: case 0x5d: case 0x5e:
        return true;
    default:
        return false;
    }
}

static unsigned kWireMul = 227;

static bool is_bytecode(const std::string& s) {
    return s.size() >= 4 && (unsigned char)s[0] == 0x0e && (unsigned char)s[1] == 0x03;
}

static bool varint_at(const unsigned char* d, size_t size, size_t& off, uint64_t& v) {
    v = 0;
    int sh = 0;
    for (;;) {
        if (off >= size) return false;
        unsigned char b = d[off++];
        v |= (uint64_t)(b & 0x7f) << sh;
        if (b < 0x80) return true;
        sh += 7;
        if (sh > 63) return false;
    }
}

// Rewrite the low opcode byte of every instruction word, in place. Returns an
// empty string on success, or a reason.
static std::string remap_to_wire(std::string& buf) {
    const unsigned char* d = (const unsigned char*)buf.data();
    size_t size = buf.size();
    size_t off = 2;
    uint64_t nstr = 0;
    if (!varint_at(d, size, off, nstr) || nstr > 1000000) return "bad string count";
    for (uint64_t i = 0; i < nstr; i++) {
        uint64_t l = 0;
        if (!varint_at(d, size, off, l) || l > size || off + l > size) return "bad string";
        off += l;
    }
    for (;;) {
        if (off >= size) return "truncated header";
        unsigned char b = d[off++];
        if (b == 0) break;
        uint64_t v = 0;
        if (!varint_at(d, size, off, v)) return "bad userdata map";
    }
    uint64_t nproto = 0;
    if (!varint_at(d, size, off, nproto) || nproto > 100000) return "bad proto count";
    unsigned char* w = (unsigned char*)buf.data();
    int bad = 0;
    unsigned first_bad = 0;
    for (uint64_t f = 0; f < nproto; f++) {
        uint64_t fsize = 0;
        if (!varint_at(d, size, off, fsize) || off + fsize > size || fsize < 6)
            return "bad proto size";
        size_t fend = off + fsize;
        size_t p = off + 5;
        uint64_t tis = 0;
        if (!varint_at(d, size, p, tis) || p + tis > fend) return "bad typeinfo";
        p += tis;
        uint64_t ic = 0;
        if (!varint_at(d, size, p, ic) || p + (size_t)ic * 4 > fend) return "bad code size";
        size_t i = 0;
        while (i < ic) {
            unsigned s = w[p + i * 4];
            if (s > 0x5e) {
                ++bad;
                if (!first_bad) first_bad = s;
            }
            w[p + i * 4] = (unsigned char)((kWireMul * s) & 0xff);
            i += aux_opcode(s) ? 2 : 1;
        }
        off = fend;
    }
    if (bad) {
        char b[128];
        snprintf(b, sizeof b, "chunk not remappable: %d unexpected opcode(s), first 0x%02x",
                 bad, first_bad);
        return b;
    }
    return std::string();
}

// ---------------------------------------------------------------- egl probe
// The guest links libEGL/libGLESv2 and imports eglSwapBuffers, so this is the
// per-frame point a native overlay would draw from (the same place every Android
// mod menu hooks). For now it only proves the symbol reaches us and counts
// frames; if it never fires, Sober resolves EGL behind its own shim and an
// overlay would have to detour the loaded libEGL instead.
typedef unsigned (*egl_swap_fn)(void*, void*);
static unsigned long g_swap_n = 0;

extern "C" __attribute__((visibility("default")))
unsigned eglSwapBuffers(void* dpy, void* surf) {
    static egl_swap_fn real = nullptr;
    if (real == nullptr) real = (egl_swap_fn)dlsym(RTLD_NEXT, "eglSwapBuffers");
    unsigned long n = ++g_swap_n;
    if (n == 1 || (n % 600) == 0)
        emit("EGL swap n=%lu dpy=%p surf=%p real=%p\n", n, dpy, surf, (void*)real);
    if (real == nullptr) return 0;
    return real(dpy, surf);
}

// ------------------------------------------------------------ native bridge
// The chunk calls back into the hook by yielding. `lua_yield` leaves the
// yielded values at [L->base, L->top) (ldo.cpp: `L->base = L->top - nresults`),
// so the pump reads them positionally and resumes the same thread with the
// result via lua_resume(L, from, n). Two things the client cannot do itself
// become possible: real HttpGet (HttpService refuses anything but a game
// server) and loadstring (the client ships no Luau compiler).
typedef int (*pushlstring_fn)(void* L, const char* s, size_t n);
static pushlstring_fn p_pushlstring = nullptr;

struct CurlApi {
    void* handle = nullptr;
    void* (*init)() = nullptr;
    int (*setopt)(void*, int, ...) = nullptr;
    int (*perform)(void*) = nullptr;
    void (*cleanup)(void*) = nullptr;
    int (*getinfo)(void*, int, ...) = nullptr;
    void* (*slist_append)(void*, const char*) = nullptr;
    void (*slist_free_all)(void*) = nullptr;
};
static CurlApi g_curl;

struct HttpReply {
    long status = 0;
    std::string body;
    std::string headers;
};

static size_t curl_sink(char* p, size_t sz, size_t n, void* ud) {
    size_t total = sz * n;
    if (total && total < (32u << 20)) ((std::string*)ud)->append(p, total);
    return total;
}

static size_t curl_head(char* p, size_t sz, size_t n, void* ud) {
    size_t total = sz * n;
    if (total && total < (1u << 20)) ((std::string*)ud)->append(p, total);
    return total;
}

static bool curl_load() {
    if (g_curl.handle) return true;
    static const char* names[] = {
        "libcurl.so.4", "libcurl.so",
        "/usr/lib/x86_64-linux-gnu/libcurl.so.4", nullptr};
    for (int i = 0; names[i]; i++) {
        void* h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
        if (!h) continue;
        g_curl.init = (void* (*)())dlsym(h, "curl_easy_init");
        g_curl.setopt = (int (*)(void*, int, ...))dlsym(h, "curl_easy_setopt");
        g_curl.perform = (int (*)(void*))dlsym(h, "curl_easy_perform");
        g_curl.cleanup = (void (*)(void*))dlsym(h, "curl_easy_cleanup");
        g_curl.getinfo = (int (*)(void*, int, ...))dlsym(h, "curl_easy_getinfo");
        g_curl.slist_append = (void* (*)(void*, const char*))dlsym(h, "curl_slist_append");
        g_curl.slist_free_all = (void (*)(void*))dlsym(h, "curl_slist_free_all");
        if (!g_curl.init || !g_curl.setopt || !g_curl.perform || !g_curl.cleanup ||
            !g_curl.getinfo)
            continue;
        g_curl.handle = h;
        emit("HTTP libcurl=%s\n", names[i]);
        return true;
    }
    emit("HTTP libcurl unavailable\n");
    return false;
}

// CURLOPT_* / CURLINFO_* numbers are frozen by libcurl's ABI.
enum : int {
    CURLOPT_WRITEDATA_ = 10001, CURLOPT_URL_ = 10002, CURLOPT_TIMEOUT_ = 13,
    CURLOPT_POSTFIELDS_ = 10015, CURLOPT_HTTPHEADER_ = 10023,
    CURLOPT_HEADERDATA_ = 10029, CURLOPT_CUSTOMREQUEST_ = 10036,
    CURLOPT_POSTFIELDSIZE_ = 60, CURLOPT_FOLLOWLOCATION_ = 52,
    CURLOPT_SSL_VERIFYPEER_ = 64, CURLOPT_SSL_VERIFYHOST_ = 81,
    CURLOPT_NOSIGNAL_ = 99, CURLOPT_USERAGENT_ = 10018,
    CURLOPT_WRITEFUNCTION_ = 20011, CURLOPT_HEADERFUNCTION_ = 20079,
    CURLOPT_ACCEPT_ENCODING_ = 10102,
    CURLINFO_RESPONSE_CODE_ = 0x200002
};

// Request spec travels in the second bridge argument so the protocol stays at
// two strings: "METHOD\nHeader: v\n...\n\nBODY".
static void parse_spec(const std::string& spec, std::string& method,
                       std::vector<std::string>& hdrs, std::string& body) {
    method = "GET";
    hdrs.clear();
    body.clear();
    if (spec.empty()) return;
    size_t split = spec.find("\n\n");
    std::string head = split == std::string::npos ? spec : spec.substr(0, split);
    if (split != std::string::npos) body = spec.substr(split + 2);
    size_t pos = 0;
    bool first = true;
    for (;;) {
        size_t nl = head.find('\n', pos);
        std::string line = head.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (first) {
            if (!line.empty()) method = line;
            first = false;
        } else if (!line.empty()) {
            hdrs.push_back(line);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
}

// Performed inside the client process, by the client's own libcurl. HttpService
// and HttpEnabled are not involved at any point: this is the same shape every
// executor ships, and a game setting cannot turn it off.
static bool http_fetch(const std::string& url, const std::string& spec,
                       HttpReply& out, std::string& err) {
    out = HttpReply();
    if (url.size() < 8 || url.compare(0, 4, "http") != 0) {
        err = "HttpGet: bad url";
        return false;
    }
    if (!curl_load()) { err = "HttpGet: libcurl unavailable"; return false; }

    std::string method, body;
    std::vector<std::string> hdrs;
    parse_spec(spec, method, hdrs, body);

    void* h = g_curl.init();
    if (!h) { err = "HttpGet: curl init failed"; return false; }

    void* list = nullptr;
    if (g_curl.slist_append) {
        for (size_t i = 0; i < hdrs.size(); i++) list = g_curl.slist_append(list, hdrs[i].c_str());
    }

    g_curl.setopt(h, CURLOPT_URL_, url.c_str());
    g_curl.setopt(h, CURLOPT_WRITEFUNCTION_, (void*)&curl_sink);
    g_curl.setopt(h, CURLOPT_WRITEDATA_, (void*)&out.body);
    g_curl.setopt(h, CURLOPT_HEADERFUNCTION_, (void*)&curl_head);
    g_curl.setopt(h, CURLOPT_HEADERDATA_, (void*)&out.headers);
    if (list) g_curl.setopt(h, CURLOPT_HTTPHEADER_, list);
    if (method != "GET" && !method.empty()) {
        g_curl.setopt(h, CURLOPT_CUSTOMREQUEST_, method.c_str());
        if (!body.empty()) {
            g_curl.setopt(h, CURLOPT_POSTFIELDS_, body.c_str());
            g_curl.setopt(h, CURLOPT_POSTFIELDSIZE_, (long)body.size());
        }
    }
    g_curl.setopt(h, CURLOPT_FOLLOWLOCATION_, 1L);
    g_curl.setopt(h, CURLOPT_TIMEOUT_, 30L);
    g_curl.setopt(h, CURLOPT_NOSIGNAL_, 1L);
    g_curl.setopt(h, CURLOPT_SSL_VERIFYPEER_, 0L);
    g_curl.setopt(h, CURLOPT_SSL_VERIFYHOST_, 0L);
    g_curl.setopt(h, CURLOPT_ACCEPT_ENCODING_, "");
    g_curl.setopt(h, CURLOPT_USERAGENT_, "Roblox/WinInet");

    int rc = g_curl.perform(h);
    long code = 0;
    g_curl.getinfo(h, CURLINFO_RESPONSE_CODE_, &code);
    out.status = code;
    g_curl.cleanup(h);
    if (list && g_curl.slist_free_all) g_curl.slist_free_all(list);
    if (rc != 0) {
        char nb[96];
        snprintf(nb, sizeof nb, "HttpGet: curl error %d", rc);
        err = nb;
        out.body.clear();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- execfs
// Executor file API, rooted in one directory and reachable only through the
// bridge. Paths are relative; ".." is refused so a script cannot walk out.
#define EXECFS sp("scratch/execfs")

static std::string fs_full(const std::string& rel) {
    std::string r = rel;
    while (!r.empty() && r[0] == '/') r.erase(0, 1);
    std::string full = EXECFS;
    full += "/";
    full += r;
    return full;
}

static void fs_mkdirs(const std::string& full) {
    for (size_t i = 1; i <= full.size(); i++) {
        if (i != full.size() && full[i] != '/') continue;
        std::string part = full.substr(0, i);
        mkdir(part.c_str(), 0755);
    }
}

static bool fs_rmtree(const std::string& full) {
    DIR* d = opendir(full.c_str());
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            std::string child = full + "/" + n;
            struct stat st;
            if (stat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) fs_rmtree(child);
            else unlink(child.c_str());
        }
        closedir(d);
    }
    return rmdir(full.c_str()) == 0;
}

static bool fs_op(const std::string& sub, const std::string& arg, std::string& out,
                  std::string& err) {
    out.clear();
    std::string rel = arg, data;
    size_t nl = arg.find('\n');
    if (nl != std::string::npos) { rel = arg.substr(0, nl); data = arg.substr(nl + 1); }
    if (rel.find("..") != std::string::npos) { err = "invalid path"; return false; }
    std::string full = fs_full(rel);

    if (sub == "write" || sub == "append") {
        size_t slash = full.rfind('/');
        if (slash != std::string::npos) fs_mkdirs(full.substr(0, slash));
        FILE* f = fopen(full.c_str(), sub == "write" ? "wb" : "ab");
        if (!f) { err = "open failed"; return false; }
        if (!data.empty() && fwrite(data.data(), 1, data.size(), f) != data.size()) {
            fclose(f);
            err = "write failed";
            return false;
        }
        fclose(f);
        return true;
    }
    if (sub == "read") {
        FILE* f = fopen(full.c_str(), "rb");
        if (!f) { err = "not found"; return false; }
        char b[8192];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) {
            out.append(b, n);
            if (out.size() > (32u << 20)) break;
        }
        fclose(f);
        return true;
    }
    if (sub == "del") {
        if (unlink(full.c_str()) != 0) { err = "not found"; return false; }
        return true;
    }
    if (sub == "isfile" || sub == "isdir") {
        struct stat st;
        if (stat(full.c_str(), &st) != 0) { out = "0"; return true; }
        bool want_file = sub == "isfile";
        out = (S_ISREG(st.st_mode) && want_file) || (S_ISDIR(st.st_mode) && !want_file) ? "1" : "0";
        return true;
    }
    if (sub == "mkdir") {
        fs_mkdirs(full);
        return true;
    }
    if (sub == "rmdir") {
        fs_rmtree(full);
        return true;
    }
    if (sub == "list") {
        DIR* d = opendir(full.c_str());
        if (!d) { err = "not found"; return false; }
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            std::string child = full + "/" + n;
            struct stat st;
            const char* kind = (stat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                                   ? "folder" : "file";
            out += n + "\t" + kind + "\n";
        }
        closedir(d);
        return true;
    }
    err = "unknown fs op";
    return false;
}

static void* g_rpc_parent = nullptr;

static void push_number(void* L, double v) {
    uint64_t top = rd64((char*)L + L_TOP);
    if (!top) return;
    memcpy((void*)top, &v, 8);
    uint32_t tag = 3;  // LUA_TNUMBER
    memcpy((void*)(top + TV_TAG), &tag, 4);
    wr64((char*)L + L_TOP, top + 16);
}

static void push_bool(void* L, bool v) {
    uint64_t top = rd64((char*)L + L_TOP);
    if (!top) return;
    wr64((void*)top, v ? 1 : 0);
    uint32_t tag = 1;  // LUA_TBOOLEAN
    memcpy((void*)(top + TV_TAG), &tag, 4);
    wr64((char*)L + L_TOP, top + 16);
}

static void push_string(void* L, const std::string& s) {
    if (p_pushlstring) p_pushlstring(L, s.data(), s.size());
}

static bool stack_string(void* L, uint64_t slot, std::string& out, size_t limit) {
    uint64_t top = rd64((char*)L + L_TOP);
    if (!top || slot + 16 > top) return false;
    uint32_t tag = 0;
    memcpy(&tag, (void*)(slot + TV_TAG), 4);
    if (tag != LUA_TSTRING) return false;
    uint64_t ts = rd64((void*)slot);
    if (!ts) return false;
    int32_t len = 0;
    memcpy(&len, (void*)(ts + TS_LEN), 4);
    if (len < 0 || (size_t)len > limit) return false;
    out.assign((const char*)(ts + TS_DATA), (size_t)len);
    return true;
}

static bool compile_chunk(const std::string& source, std::string& bc, std::string& err) {
    Luau::CompileOptions opts;
    opts.debugLevel = 1;
    // Optimizer on: the convention's debug.getconstant(s) tests assert the
    // constant ordering O1 produces. debug.getstack/setstack would need the
    // caller's registers exactly as written, which folding removes, so those two
    // stay refusing rather than trading two passing tests for one.
    std::string raw = Luau::compile(source, opts);
    if (raw.empty()) { err = "loadstring: compile failed"; return false; }
    if ((unsigned char)raw[0] == 0) {
        err = std::string("loadstring:") + (raw.c_str() + 1);
        return false;
    }
    std::string why = remap_to_wire(raw);
    if (!why.empty()) { err = "loadstring: " + why; return false; }
    bc.swap(raw);
    return true;
}

#include <vector>

// ---------------------------------------------------------------- closure hook
// hookfunction needs the live Closure layout. Nothing here is assumed: the shim
// hands over closures whose chunk names are known, and an offset is used only
// if it makes every one of those names resolve through Proto->source. A layout
// that does not validate refuses before a single byte is written.
struct ClosureLayout {
    size_t p_off = 0, src_off = 0, data_off = 0;
    size_t nups_off = 0, isc_off = 0, up_off = 0, stack_off = 0;
    size_t proto_stack_off = 0;   // maxstacksize inside the Proto header
    bool up_indirect = false;
};

static bool safe_mem(uint64_t addr, void* out, size_t n) {
    if (sigsetjmp(g_probe_jb, 1) != 0) {
        g_probe_guard = 0;
        return false;
    }
    g_probe_guard = 1;
    memcpy(out, (void*)addr, n);
    g_probe_guard = 0;
    return true;
}

static bool safe_u8(uint64_t addr, uint8_t* out) { return safe_mem(addr, out, 1); }

static bool string_at(uint64_t ts, const std::string& name, size_t* off_out) {
    if (name.empty() || name.size() > 64) return false;
    for (size_t off = 0x10; off <= 0x28; off += 8) {
        char buf[64];
        if (!safe_mem(ts + off, buf, name.size())) continue;
        if (memcmp(buf, name.data(), name.size()) == 0) {
            *off_out = off;
            return true;
        }
    }
    return false;
}

static bool proto_has_source(uint64_t proto, const std::string& name, size_t* src_off,
                             size_t* data_off) {
    for (size_t off = 0x08; off <= 0xC0; off += 8) {
        uint64_t ts = 0;
        if (!safe_rd64(proto + off, &ts)) return false;
        if (ts < 0x10000 || (ts & 7)) continue;
        size_t d = 0;
        if (string_at(ts, name, &d)) {
            *src_off = off;
            *data_off = d;
            return true;
        }
    }
    return false;
}

static bool closure_has_proto(uint64_t cl, const std::string& name, size_t* p_off,
                              size_t* src_off, size_t* data_off) {
    for (size_t off = 0x08; off <= 0x40; off += 8) {
        uint64_t p = 0;
        if (!safe_rd64(cl + off, &p)) return false;
        if (p < 0x10000 || (p & 7)) continue;
        size_t s = 0, d = 0;
        if (proto_has_source(p, name, &s, &d)) {
            *p_off = off;
            *src_off = s;
            *data_off = d;
            return true;
        }
    }
    return false;
}

static bool tv_function(void* L, uint64_t slot, uint64_t* cl) {
    uint64_t top = rd64((char*)L + L_TOP);
    if (!top || slot + 16 > top) return false;
    uint32_t tag = 0;
    memcpy(&tag, (void*)(slot + TV_TAG), 4);
    if (tag != LUA_TFUNCTION) return false;
    uint64_t v = rd64((void*)slot);
    if (!v || (v & 7) || v < 0x10000) return false;
    *cl = v;
    return true;
}

static bool probe_layout(uint64_t lua_fn, uint64_t one, uint64_t carrier, uint64_t cfn,
                         const std::string& lua_name, const std::string& one_name,
                         const std::string& carry_name, const std::string& upvalue,
                         ClosureLayout& lay, std::string& why) {
    size_t p1, p2, p3, s1, s2, s3, d1, d2, d3;
    if (!closure_has_proto(lua_fn, lua_name, &p1, &s1, &d1) ||
        !closure_has_proto(one, one_name, &p2, &s2, &d2) ||
        !closure_has_proto(carrier, carry_name, &p3, &s3, &d3)) {
        why = "hook: Closure layout not recognised";
        return false;
    }
    if (p1 != p2 || p1 != p3 || s1 != s2 || s1 != s3 || d1 != d2 || d1 != d3) {
        why = "hook: Closure layout is inconsistent";
        return false;
    }
    lay.p_off = p1;
    lay.src_off = s1;
    lay.data_off = d1;

    bool have_nups = false;
    for (size_t off = 0; off <= 0x18; ++off) {
        uint8_t a = 0xff, b = 0xff, c = 0xff;
        if (!safe_u8(lua_fn + off, &a) || !safe_u8(one + off, &b) ||
            !safe_u8(carrier + off, &c))
            continue;
        if (a == 0 && b == 1 && c == 32) {
            lay.nups_off = off;
            have_nups = true;
            break;
        }
    }
    if (!have_nups) {
        char line[512];
        int o = 0;
        for (int k = 0; k < 3; ++k) {
            uint64_t cl = k == 0 ? lua_fn : (k == 1 ? one : carrier);
            o += snprintf(line + o, sizeof line - o, " %s=", k == 0 ? "stub" : (k == 1 ? "one" : "carrier"));
            for (int i = 0; i < 0x18 && o < (int)sizeof line - 4; ++i) {
                uint8_t v = 0xff;
                if (safe_u8(cl + i, &v)) o += snprintf(line + o, sizeof line - o, "%02x", v);
                else { o += snprintf(line + o, sizeof line - o, "??"); }
            }
        }
        emit("NUPSCAN%s\n", line);
        // The count may live in Proto in this fork. Dump the first 0x20 bytes of
        // each closure's Proto so the offset is read, not guessed.
        for (int k = 0; k < 3; ++k) {
            uint64_t cl = k == 0 ? lua_fn : (k == 1 ? one : carrier);
            uint64_t p = 0;
            if (!safe_rd64(cl + lay.p_off, &p)) continue;
            o = snprintf(line, sizeof line, "PROTOSCAN %s p=0x%llx",
                         k == 0 ? "stub" : (k == 1 ? "one" : "carrier"),
                         (unsigned long long)p);
            for (int i = 0; i < 0x20 && o < (int)sizeof line - 4; ++i) {
                uint8_t v = 0xff;
                if (safe_u8(p + i, &v)) o += snprintf(line + o, sizeof line - o, "%02x", v);
                else { o += snprintf(line + o, sizeof line - o, "??"); }
            }
            emit("%s\n", line);
        }
        why = "hook: Closure upvalue count not recognised";
        return false;
    }

    bool have_isc = false;
    for (size_t off = 0; off <= 0x10; ++off) {
        uint8_t a = 0xff, b = 0xff, c = 0xff, d = 0xff;
        if (!safe_u8(lua_fn + off, &a) || !safe_u8(one + off, &b) ||
            !safe_u8(carrier + off, &c) || !safe_u8(cfn + off, &d))
            continue;
        if (a == 0 && b == 0 && c == 0 && d == 1) {
            lay.isc_off = off;
            have_isc = true;
            break;
        }
    }
    if (!have_isc) {
        why = "hook: Closure isC flag not recognised";
        return false;
    }

    lay.up_indirect = false;
    bool have_up = false;
    for (size_t off = lay.p_off + 8; off <= lay.p_off + 0x60 && !have_up; off += 8) {
        uint64_t v = 0;
        if (!safe_rd64(one + off, &v)) break;
        if (v < 0x10000 || (v & 7)) continue;
        uint32_t tag = 0;
        if (safe_mem(one + off + TV_TAG, &tag, 4) && tag == LUA_TSTRING) {
            size_t d = 0;
            if (string_at(v, upvalue, &d)) {
                lay.up_off = off;
                lay.up_indirect = false;
                have_up = true;
                break;
            }
        }
        uint64_t ts = 0;
        uint32_t tag2 = 0;
        if (safe_rd64(v, &ts) && safe_mem(v + TV_TAG, &tag2, 4) && tag2 == LUA_TSTRING) {
            size_t d = 0;
            if (string_at(ts, upvalue, &d)) {
                lay.up_off = off;
                lay.up_indirect = true;
                have_up = true;
                break;
            }
        }
    }
    if (!have_up) {
        why = "hook: Closure upvalues not recognised";
        return false;
    }

    // The carrier's 32 slots prove the array exists and is ours. They need not
    // be empty: this compiler drops captured locals that are constants, so the
    // carrier is built with runtime values, and the copy simply overwrites the
    // first `n` of them. Only readability is required.
    for (size_t i = 0; i < 32; ++i) {
        uint32_t tag = 0xff;
        if (lay.up_indirect) {
            uint64_t arr = 0;
            if (!safe_rd64(carrier + lay.up_off, &arr) ||
                !safe_mem(arr + i * 16 + TV_TAG, &tag, 4)) {
                why = "hook: upvalue array unreadable";
                return false;
            }
        } else if (!safe_mem(carrier + lay.up_off + i * 16 + TV_TAG, &tag, 4)) {
            why = "hook: upvalue slot unreadable";
            return false;
        }
    }

    // The closure caches its frame size in one byte whose value equals the
    // Proto's maxstacksize. Find the pair of offsets where every probe closure
    // agrees with its own Proto, and where the three values are not all equal
    // (so a constant header/padding byte cannot match by coincidence).
    bool have_stack = false;
    size_t proto_stack_off = 0;
    for (size_t co = 1; co <= 0x10 && !have_stack; ++co) {
        for (size_t po = 0; po <= 0x10 && !have_stack; ++po) {
            uint8_t v[3] = {0, 0, 0};
            bool ok = true;
            for (int k = 0; k < 3 && ok; ++k) {
                uint64_t cl = k == 0 ? lua_fn : (k == 1 ? one : carrier);
                uint64_t pr = 0;
                uint8_t cb = 0, pb = 0;
                if (!safe_rd64(cl + lay.p_off, &pr) || !pr ||
                    !safe_u8(cl + co, &cb) || !safe_u8(pr + po, &pb) || cb != pb ||
                    cb == 0 || cb > 96) {
                    ok = false;
                    break;
                }
                v[k] = cb;
            }
            if (!ok) continue;
            if (v[0] == v[1] && v[1] == v[2]) continue;
            lay.stack_off = co;
            proto_stack_off = po;
            have_stack = true;
        }
    }
    if (!have_stack) {
        why = "hook: Closure stack size not recognised";
        return false;
    }
    lay.proto_stack_off = proto_stack_off;
    return true;
}

static void push_value(void* L, uint64_t slot) {
    uint64_t top = rd64((char*)L + L_TOP);
    if (!top) return;
    memcpy((void*)top, (void*)slot, 16);
    wr64((char*)L + L_TOP, top + 16);
}

static bool do_hook(void* L, uint64_t base, std::string& why) {
    std::string meta;
    if (!stack_string(L, base + 16, meta, 512)) {
        why = "hook: missing metadata";
        return false;
    }
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i <= meta.size(); ++i) {
        if (i == meta.size() || meta[i] == '\n') {
            parts.push_back(meta.substr(start, i - start));
            start = i + 1;
        }
    }
    if (parts.size() != 5) {
        why = "hook: bad metadata";
        return false;
    }

    uint64_t target = 0, stub = 0, carrier = 0, one = 0, cfn = 0;
    if (!tv_function(L, base + 32, &target) || !tv_function(L, base + 48, &stub) ||
        !tv_function(L, base + 64, &carrier) || !tv_function(L, base + 80, &one) ||
        !tv_function(L, base + 96, &cfn)) {
        why = "hook: function arguments missing";
        return false;
    }

    {
        static int logged = 0;
        if (logged++ < 4)
            emit("HOOK target=0x%llx stub=0x%llx carrier=0x%llx one=0x%llx\n",
                 (unsigned long long)target, (unsigned long long)stub,
                 (unsigned long long)carrier, (unsigned long long)one);
    }
    ClosureLayout lay;
    if (!probe_layout(stub, one, carrier, cfn, parts[2], parts[1], parts[3], parts[4], lay, why))
        return false;
    {
        static int logged = 0;
        if (logged++ < 4)
            emit("HOOK layout p=%zu nups=%zu isc=%zu up=%zu ind=%d stack=%zu/%zu\n",
                 lay.p_off, lay.nups_off, lay.isc_off, lay.up_off, (int)lay.up_indirect,
                 lay.stack_off, lay.proto_stack_off);
    }

    uint8_t isc = 0xff, n = 0xff, cn = 0xff;
    if (!safe_u8(target + lay.isc_off, &isc) || isc != 0) {
        why = "hookfunction: C closures are not supported";
        return false;
    }
    if (!safe_u8(target + lay.nups_off, &n) ||
        !safe_u8(carrier + lay.nups_off, &cn)) {
        why = "hook: upvalue count unreadable";
        return false;
    }
    if (n > cn) {
        why = "hookfunction: too many upvalues for the carrier";
        return false;
    }

    uint64_t orig_p = 0, stub_p = 0, probe = 0;
    if (!safe_rd64(target + lay.p_off, &orig_p) || !safe_rd64(stub + lay.p_off, &stub_p) ||
        orig_p < 0x10000 || stub_p < 0x10000 || !safe_rd64(orig_p, &probe)) {
        why = "hook: Proto pointer unreadable";
        return false;
    }

    {
        static int logged = 0;
        if (logged++ < 4)
            emit("HOOK up n=%u cn=%u orig_p=0x%llx stub_p=0x%llx\n", (unsigned)n,
                 (unsigned)cn, (unsigned long long)orig_p, (unsigned long long)stub_p);
    }
    // Copy the original upvalues into the carrier before the target loses them.
    if (lay.up_indirect) {
        uint64_t sa = 0, da = 0;
        if (!safe_rd64(target + lay.up_off, &sa) || !safe_rd64(carrier + lay.up_off, &da)) {
            why = "hook: upvalue array unreadable";
            return false;
        }
        char buf[16];
        for (size_t i = 0; i < n; ++i) {
            if (!safe_mem(sa + i * 16, buf, 16)) {
                why = "hook: upvalue copy failed";
                return false;
            }
            memcpy((void*)(da + i * 16), buf, 16);
        }
    } else {
        char buf[16];
        for (size_t i = 0; i < n; ++i) {
            if (!safe_mem(target + lay.up_off + i * 16, buf, 16)) {
                why = "hook: upvalue copy failed";
                return false;
            }
            memcpy((void*)(carrier + lay.up_off + i * 16), buf, 16);
        }
    }

    uint8_t tstack = 0;
    if (!safe_u8(target + lay.stack_off, &tstack) || tstack == 0) {
        why = "hook: target frame size unreadable";
        return false;
    }
    uint8_t sstack = 0;
    if (!safe_rd64(stub + lay.p_off, &stub_p) || !stub_p ||
        !safe_u8(stub_p + lay.proto_stack_off, &sstack) || sstack == 0) {
        why = "hook: stub frame size unreadable";
        return false;
    }
    {
        static int logged = 0;
        if (logged++ < 6)
            emit("HOOK stack target=%u stub=%u off=%zu/%zu\n", (unsigned)tstack,
                 (unsigned)sstack, lay.stack_off, lay.proto_stack_off);
    }

    // The carrier runs the original Proto, so it keeps the target's frame size.
    memcpy((void*)(carrier + lay.stack_off), &tstack, 1);
    wr64((void*)(carrier + lay.p_off), orig_p);
    // The target now runs the stub's Proto and must carry the stub's frame size;
    // a smaller cached size lets the stub write past ci->top and corrupt the
    // caller's stack slots.
    memcpy((void*)(target + lay.stack_off), &sstack, 1);
    wr64((void*)(target + lay.p_off), stub_p);
    return true;
}

// ------------------------------------------------------------- nested protos
// debug.getproto(s) needs the Proto's nested-Proto table. Measured on this
// build: the Proto** array is at +0x10 and its length at +0xb4; nested Protos
// share the parent's source TString, so both offsets are validated here by
// requiring every entry to resolve through the same source. A Proto that does
// not validate refuses instead of handing back a pointer the VM would execute.
static bool find_protos(uint64_t proto, uint64_t* arr, unsigned* count) {
    uint64_t src = 0;
    if (!safe_rd64(proto + 0x08, &src) || src < 0x10000) return false;
    uint64_t w = 0;
    if (!safe_rd64(proto + 0x90, &w) || w < 0x10000 || (w & 7)) return false;
    uint32_t n = 0;
    if (!safe_mem(proto + 0x9c, &n, 4) || n > 64) return false;
    static int logged = 0;
    if (logged++ < 4) emit("PROTOF src=0x%llx arr=0x%llx n=%u\n",
                           (unsigned long long)src, (unsigned long long)w, n);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t e = 0, es = 0;
        if (!safe_rd64(w + (uint64_t)i * 8, &e) || e < 0x10000) return false;
        if (!safe_rd64(e + 0x08, &es) || es != src) return false;
    }
    *arr = w;
    *count = n;
    return true;
}

// A closure caches its frame size in a byte whose value equals the Proto's
// maxstacksize. Locate that pair on the parent, then require the nested Proto's
// frame to fit the carrier's cached size before anything is written.
static bool proto_slots(uint64_t parent, uint64_t pp, uint64_t carrier,
                        uint64_t nested) {
    for (size_t co = 1; co <= 0x10; ++co) {
        for (size_t po = 1; po <= 0x10; ++po) {
            uint8_t a = 0, b = 0, c = 0, d = 0;
            if (!safe_u8(parent + co, &a) || !safe_u8(pp + po, &b) || a != b || !a)
                continue;
            if (!safe_u8(carrier + co, &c) || !safe_u8(nested + po, &d) || !c || !d)
                continue;
            return d <= c;
        }
    }
    return false;
}

static bool mt_lookup(uintptr_t tbl, const char* key, size_t klen,
                      uintptr_t* val, uint32_t* vtag, int* slot);

// A pointer is only treated as a LuaTable when every field the mt ops touch is
// readable and in range. Used for userdata metatable candidates, where the
// offset differs by class; a wrong candidate must refuse, never reach Lua.
static bool looks_like_table(uint64_t t) {
    if (!t || (t & 7) || t < 0x10000) return false;
    uint8_t lsize = 0, ro = 0xff;
    if (!safe_u8(t + 0x04, &lsize) || lsize > 12) return false;
    if (!safe_u8(t + 0x06, &ro) || ro > 1) return false;
    uint64_t nodes = 0, mt = 0;
    if (!safe_rd64(t + 0x10, &nodes) || !nodes || (nodes & 7)) return false;
    if (!safe_rd64(t + 0x28, &mt)) return false;
    uint32_t tt = 0;
    if (!safe_mem(nodes + 28, &tt, 4)) return false;
    if ((tt & 0xf) > 11) return false;
    return true;
}

// Returns the number of values pushed for lua_resume, or -1 when the yield is
// not ours (task.wait and friends) and the scheduler has to own it.
static int rpc_dispatch(void* L) {
    if (!p_pushlstring || !p_load) return -1;
    uint64_t base = rd64((char*)L + L_BASE);
    uint64_t top = rd64((char*)L + L_TOP);
    if (!base || !top || top <= base) return -1;
    uint64_t span = top - base;
    if (span > 0x4000 || (span & 15)) return -1;
    std::string op;
    if (!stack_string(L, base, op, 40)) return -1;
    if (op != "http" && op != "loadstring" && op != "fs" && op != "getrenv" &&
        op != "hash" && op != "lz4" && op != "compile" && op != "hook" &&
        op != "mem" && op != "mt" && op != "bc" && op != "bclist")
        return -1;

    if (op == "mem") {
        // Memory introspection for layout calibration and the metatable/closure
        // surface. Opt-in: create scratch/memapi. Bounded to 4 KB per access and
        // every read goes through safe_mem (fault guard), so a wrong address
        // refuses instead of killing the client.
        std::string a1l, a2l;
        stack_string(L, base + 16, a1l, 64);
        stack_string(L, base + 32, a2l, 16u << 20);
        {
            FILE* mf = fopen(sp("scratch/memapi"), "r");
            if (!mf) {
                push_bool(L, false);
                push_string(L, "mem: disabled (create scratch/memapi)");
                return 2;
            }
            fclose(mf);
        }
        auto hexenc = [](const uint8_t* p, size_t n) {
            static const char* d = "0123456789abcdef";
            std::string o;
            o.reserve(n * 2);
            for (size_t i = 0; i < n; ++i) {
                o.push_back(d[p[i] >> 4]);
                o.push_back(d[p[i] & 15]);
            }
            return o;
        };
        auto hexval = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        auto parseNum = [](const std::string& s, uint64_t* out) {
            if (s.empty()) return false;
            errno = 0;
            char* end = nullptr;
            unsigned long long v = strtoull(s.c_str(), &end, 0);
            if (end == s.c_str() || (end && *end) || errno) return false;
            *out = (uint64_t)v;
            return true;
        };
        if (a1l == "ptr") {
            // value at base+48 -> "tag valueptr" (the payload half of a TValue)
            uint64_t top = rd64((char*)L + L_TOP);
            if (base + 64 > top) {
                push_bool(L, false);
                push_string(L, "mem: ptr needs one value");
                return 2;
            }
            uint64_t v = 0;
            uint32_t tag = 0;
            if (!safe_mem(base + 48, &v, 8) || !safe_mem(base + 48 + TV_TAG, &tag, 4)) {
                push_bool(L, false);
                push_string(L, "mem: unreadable slot");
                return 2;
            }
            char buf[64];
            snprintf(buf, sizeof buf, "%u 0x%llx", tag, (unsigned long long)v);
            push_bool(L, true);
            push_string(L, buf);
            return 2;
        }
        std::vector<uint64_t> nums;
        {
            size_t i = 0;
            while (i < a2l.size() && nums.size() < 4) {
                while (i < a2l.size() && a2l[i] == ' ') ++i;
                size_t j = i;
                while (j < a2l.size() && a2l[j] != ' ') ++j;
                if (j == i) break;
                std::string tok = a2l.substr(i, j - i);
                uint64_t v = 0;
                if (!parseNum(tok, &v)) { nums.clear(); break; }
                nums.push_back(v);
                i = j;
            }
        }
        auto fail = [&](const char* why) {
            push_bool(L, false);
            push_string(L, why);
            return 2;
        };
        if (a1l == "add") {
            if (nums.size() != 2) return fail("mem: add needs addr delta");
            char out[32];
            snprintf(out, sizeof out, "0x%llx",
                     (unsigned long long)(nums[0] + nums[1]));
            push_bool(L, true);
            push_string(L, out);
            return 2;
        }
        if (a1l == "r") {
            if (nums.size() != 3 || nums[2] > 0x1000) return fail("mem: r needs addr offset len");
            uint64_t addr = nums[0] + nums[1];
            if (addr < 0x10000) return fail("mem: bad address");
            std::vector<uint8_t> buf((size_t)nums[2]);
            if (!safe_mem(addr, buf.data(), buf.size())) return fail("mem: unreadable");
            push_bool(L, true);
            push_string(L, hexenc(buf.data(), buf.size()));
            return 2;
        }
        if (a1l == "w") {
            size_t sp = a2l.find(' ');
            if (sp == std::string::npos) return fail("mem: w needs addr offset hex");
            uint64_t addr = 0;
            if (!parseNum(a2l.substr(0, sp), &addr)) return fail("mem: bad address");
            size_t sp2 = a2l.find(' ', sp + 1);
            if (sp2 == std::string::npos) return fail("mem: w needs offset");
            uint64_t off = 0;
            if (!parseNum(a2l.substr(sp + 1, sp2 - sp - 1), &off)) return fail("mem: bad offset");
            std::string rest = a2l.substr(sp2 + 1);
            if (rest.empty() || (rest.size() & 1) || rest.size() > 0x2000) return fail("mem: bad bytes");
            addr += off;
            if (addr < 0x10000) return fail("mem: bad address");
            std::vector<uint8_t> buf(rest.size() / 2);
            for (size_t i = 0; i < buf.size(); ++i) {
                int hi = hexval(rest[i * 2]), lo = hexval(rest[i * 2 + 1]);
                if (hi < 0 || lo < 0) return fail("mem: bad hex");
                buf[i] = (uint8_t)((hi << 4) | lo);
            }
            memcpy((void*)addr, buf.data(), buf.size());
            push_bool(L, true);
            push_string(L, "1");
            return 2;
        }

        push_bool(L, false);
        push_string(L, "mem: unknown subop");
        return 2;
    }

    if (op == "mt") {
        // Table/closure primitives for the raw-metatable and upvalue surface.
        // Offsets below were read out of the live build (see
        // HOW_IT_WORKS/UNC_level.md): LuaTable readonly@0x05, lsizenode@0x04,
        // metatable@0x10, node@0x28; node key TValue@+0x10, key.tt@+0x1c;
        // Closure nupvalues@0x04, Proto@0x18, uprefs@0x20.
        std::string sub, arg;
        stack_string(L, base + 16, sub, 32);
        stack_string(L, base + 32, arg, 64);
        auto fail = [&](const char* why) {
            push_bool(L, false);
            push_string(L, why);
            return 2;
        };
        auto push_nil = [&]() {
            uint64_t top = rd64((char*)L + L_TOP);
            memset((void*)top, 0, 16);
            wr64((char*)L + L_TOP, top + 16);
        };
        auto push_value = [&](uint64_t slot) {
            uint64_t top = rd64((char*)L + L_TOP);
            if (!top) return;
            if (!safe_mem(slot, (void*)top, 16)) {
                memset((void*)top, 0, 16);
            }
            wr64((char*)L + L_TOP, top + 16);
        };
        auto arg_at = [&](uint64_t off, uint64_t* p, uint32_t* tag) -> bool {
            uint64_t top = rd64((char*)L + L_TOP);
            if (base + off + 16 > top) return false;
            if (!safe_mem(base + off, p, 8)) return false;
            if (!safe_mem(base + off + TV_TAG, tag, 4)) return false;
            return true;
        };
        auto table_arg = [&](uint64_t off, uint64_t* tp) -> bool {
            uint64_t p = 0;
            uint32_t tag = 0;
            if (!arg_at(off, &p, &tag) || tag != LUA_TTABLE || p < 0x10000) return false;
            *tp = p;
            return true;
        };
        auto func_arg = [&](uint64_t off, uint64_t* cp) -> bool {
            uint64_t p = 0;
            uint32_t tag = 0;
            if (!arg_at(off, &p, &tag) || tag != LUA_TFUNCTION || p < 0x10000) return false;
            *cp = p;
            return true;
        };
        // Reads a TValue through one level of UpVal indirection.
        auto resolve = [&](uint64_t slot, uint64_t* out_slot) -> bool {
            uint32_t tag = 0;
            if (!safe_mem(slot + TV_TAG, &tag, 4)) return false;
            if (tag != 11) {  // LUA_TUPVAL
                *out_slot = slot;
                return true;
            }
            uint64_t up = 0;
            if (!safe_rd64(slot, &up) || up < 0x10000) return false;
            uint64_t v = 0;
            if (!safe_rd64(up + 0x08, &v)) return false;
            if (v == up + 0x10) {
                *out_slot = up + 0x10;
                return true;
            }
            if (v < 0x10000) return false;
            *out_slot = v;
            return true;
        };
        // A table keeps its metatable at +0x10. A userdata (an Instance or a
        // signal) carries its class metatable somewhere in the header, and the
        // offset is not the same for every userdata subclass, so a candidate is
        // accepted only when it validates as a LuaTable before it is ever
        // handed to Lua. Guessing wrong here hands the VM a bogus table and
        // faults inside its own lookup, so a miss refuses instead.
        auto obj_mt = [&](uint64_t off, uint64_t* mt) -> bool {
            uint64_t o = 0;
            uint32_t tag = 0;
            if (!arg_at(off, &o, &tag)) return false;
            if (tag == LUA_TTABLE) return safe_rd64(o + 0x28, mt);
            if (tag != 8) return false;
            for (size_t f = 0x08; f <= 0x28; f += 8) {
                uint64_t cand = 0;
                if (!safe_rd64(o + f, &cand) || !cand) continue;
                if (looks_like_table(cand)) { *mt = cand; return true; }
            }
            return false;
        };
        if (sub == "get") {
            uint64_t mt = 0;
            if (!obj_mt(48, &mt)) return fail("mt.get: object expected");
            push_bool(L, true);
            if (mt) {
                uint64_t top = rd64((char*)L + L_TOP);
                wr64((void*)top, mt);
                uint32_t tag = LUA_TTABLE;
                memcpy((void*)(top + TV_TAG), &tag, 4);
                wr64((char*)L + L_TOP, top + 16);
            } else {
                push_nil();
            }
            return 2;
        }
        if (sub == "set") {
            uint64_t t = 0;
            if (!table_arg(48, &t)) return fail("mt.set: table expected");
            uint64_t m = 0;
            uint32_t tag = 0;
            if (!arg_at(64, &m, &tag)) return fail("mt.set: metatable expected");
            if (tag != LUA_TTABLE && tag != 0) return fail("mt.set: table or nil");
            wr64((void*)(t + 0x28), tag == 0 ? 0 : m);
            push_bool(L, true);
            push_value(base + 64);
            return 2;
        }
        if (sub == "readonly") {
            uint64_t t = 0;
            if (!table_arg(48, &t)) return fail("mt.readonly: table expected");
            // readonly is byte 0x05 in this build. Byte 0x03 changes on freeze
            // too (0xff vs 0x00) but clearing it does not lift the write guard;
            // clearing 0x05 does (measured: frozen {a=1} then f.a=2 succeeds).
            uint8_t v = (arg == "1") ? 1 : 0;
            memcpy((void*)(t + 0x06), &v, 1);
            push_bool(L, true);
            return 2;
        }
        if (sub == "hookmm" || sub == "delmm") {
            std::string name;
            stack_string(L, base + 64, name, 64);
            uint64_t fn = 0;
            uint32_t ftag = 0;
            if (sub == "hookmm" &&
                (!arg_at(80, &fn, &ftag) || ftag != LUA_TFUNCTION))
                return fail("mt.hookmm: function expected");
            // The metamethod lives in the object's metatable, not in the object.
            uint64_t mt = 0;
            if (!obj_mt(48, &mt) || !mt) return fail("mt.hookmm: no metatable");
            uint8_t lsize = 0;
            if (!safe_u8(mt + 0x04, &lsize) || lsize > 12) return fail("mt.hookmm: bad node size");
            uint64_t nodes = 0;
            if (!safe_rd64(mt + 0x10, &nodes) || !nodes) return fail("mt.hookmm: no nodes");
            unsigned count = 1u << lsize;
            for (unsigned i = 0; i < count; ++i) {
                uint64_t node = nodes + (uint64_t)i * 32;
                uint32_t ktt = 0;
                if (!safe_mem(node + 28, &ktt, 4)) continue;
                if ((ktt & 0xf) != LUA_TSTRING) continue;
                uint64_t ts = 0;
                if (!safe_rd64(node + 16, &ts) || ts < 0x10000) continue;
                int32_t len = 0;
                if (!safe_mem(ts + TS_LEN, &len, 4)) continue;
                if (len < 0 || (size_t)len != name.size()) continue;
                char buf[64];
                if (name.size() > sizeof buf) continue;
                if (!safe_mem(ts + TS_DATA, buf, name.size())) continue;
                if (memcmp(buf, name.data(), name.size()) != 0) continue;
                // Found: hand back the old value, install the new one. delmm
                // stores nil so the VM falls back to the ordinary index path.
                push_bool(L, true);
                push_value(node);
                uint64_t slot = node;
                uint64_t val = (sub == "delmm") ? 0 : fn;
                memcpy((void*)slot, &val, 8);
                uint32_t tag = (sub == "delmm") ? 0 : LUA_TFUNCTION;
                memcpy((void*)(slot + TV_TAG), &tag, 4);
                return 2;
            }
            return fail("mt.hookmm: metamethod not found");
        }
        if (sub == "proto" || sub == "pcount") {
            uint64_t parent = 0;
            if (!func_arg(48, &parent)) return fail("mt.proto: function expected");
            uint64_t pp = 0;
            if (!safe_rd64(parent + 0x18, &pp) || pp < 0x10000)
                return fail("mt.proto: no proto");
            {
                static int logged = 0;
                if (logged++ < 4)
                    emit("PROTO parent=0x%llx proto=0x%llx n=0x%llx\n",
                         (unsigned long long)parent, (unsigned long long)pp,
                         (unsigned long long)(arg.empty() ? 0 : (uint64_t)atoi(arg.c_str())));
            }
            uint64_t arr = 0;
            unsigned count = 0;
            if (!find_protos(pp, &arr, &count)) return fail("mt.proto: no nested protos");
            {
                static int logged = 0;
                if (logged++ < 4)
                    emit("PROTO arr=0x%llx count=%u\n", (unsigned long long)arr, count);
            }
            if (sub == "pcount") {
                push_bool(L, true);
                push_string(L, std::to_string(count));
                return 2;
            }
            int idx = atoi(arg.c_str());
            if (idx < 1 || (unsigned)idx > count) return fail("mt.proto: index out of range");
            uint64_t nested = 0;
            if (!safe_rd64(arr + (uint64_t)(idx - 1) * 8, &nested) || nested < 0x10000)
                return fail("mt.proto: slot unreadable");
            uint64_t carrier = 0;
            if (!func_arg(64, &carrier)) return fail("mt.proto: carrier missing");

            // The carrier is a closure compiled with 32 spare upvalue slots; it
            // is retargeted at the nested Proto and receives the parent's
            // upvalues, which is where a nested Proto resolves its captures.
            uint8_t isc = 0xff, cn = 0, pn = 0;
            if (!safe_u8(carrier + 0x06, &isc) || isc != 0)
                return fail("mt.proto: carrier is a C closure");
            if (!safe_u8(carrier + 0x04, &cn)) return fail("mt.proto: carrier unreadable");
            if (!safe_u8(parent + 0x04, &pn)) return fail("mt.proto: parent unreadable");
            if (pn > cn) return fail("mt.proto: carrier too small");
            emit("PROTO carrier=0x%llx nested=0x%llx cn=%u pn=%u\n",
                 (unsigned long long)carrier, (unsigned long long)nested,
                 (unsigned)cn, (unsigned)pn);
            if (!proto_slots(parent, pp, carrier, nested))
                return fail("mt.proto: frame size mismatch");

            // uprefs are inline TValues at closure+0x20 (the mt op's upget
            // walks them the same way); tag 11 entries are open upvalues and
            // stay alive through the tag, so a raw 16-byte copy is correct.
            uint64_t po = parent + 0x20, co = carrier + 0x20;
            char buf[16];
            for (size_t i = 0; i < pn; ++i) {
                if (!safe_mem(po + i * 16, buf, 16))
                    return fail("mt.proto: upvalue copy failed");
                memcpy((void*)(co + i * 16), buf, 16);
            }
            wr64((void*)(carrier + 0x18), nested);
            push_bool(L, true);
            push_value(base + 64);
            return 2;
        }
        if (sub == "stack" || sub == "stackdump" || sub == "stackset") {
            // debug.getstack(level, index): walk back `level` CallInfos from the
            // one that yielded, then read that frame's register file. The
            // CallInfo array is contiguous (48-byte entries on this build), and
            // the frame's registers start at base (the function slot's TValue is
            // at base-16). Bounds are checked against base_ci/end_ci and the
            // stack range before anything is read.
            int level = 1, idx = 0;
            sscanf(arg.c_str(), "%d:%d", &level, &idx);
            if (level < 1) level = 1;
            // A negative index wraps the uint64 multiply below and walks the
            // slot below the register base; the range checks then pass because
            // the wrapped address still sits inside the stack allocation.
            if (idx < 0) return fail("mt.stack: bad index");
            uint64_t ci = 0, bci = 0, eci = 0, stack = 0, slast = 0;
            if (!safe_rd64((uint64_t)L + L_CI, &ci) || !ci)
                return fail("mt.stack: no frame");
            safe_rd64((uint64_t)L + L_BASE_CI, &bci);
            safe_rd64((uint64_t)L + L_END_CI, &eci);
            safe_rd64((uint64_t)L + L_STACK, &stack);
            safe_rd64((uint64_t)L + L_STACK_LAST, &slast);
            if (!bci || !eci || eci <= bci || (eci - bci) % 48)
                return fail("mt.stack: no frame array");
            for (int i = 0; i < level; i++) {
                if (ci <= bci || ci > eci) return fail("mt.stack: level out of range");
                ci -= 48;
            }
            uint64_t base = 0;
            if (!safe_rd64(ci + 0x10, &base) || !base || base < stack || base >= slast)
                return fail("mt.stack: no register base");
            if (sub == "stackdump") {
                std::string out;
                for (int i = -2; i <= 8; i++) {
                    uint64_t slot = base + (uint64_t)i * 16;
                    uint32_t t = 99;
                    uint64_t v = 0;
                    if (!safe_mem(slot + TV_TAG, &t, 4) || !safe_rd64(slot, &v)) continue;
                    char b[96];
                    if (t == LUA_TSTRING) {
                        int32_t len = 0;
                        if (v && safe_mem(v + TS_LEN, &len, 4) && len > 0 && len < 40) {
                            char sb[41] = {0};
                            if (safe_mem(v + TS_DATA, sb, (size_t)len))
                                snprintf(b, sizeof b, "%d:s:%s", i, sb);
                            else
                                snprintf(b, sizeof b, "%d:t%u", i, t);
                        } else snprintf(b, sizeof b, "%d:t%u", i, t);
                    } else {
                        snprintf(b, sizeof b, "%d:t%u", i, t);
                    }
                    if (!out.empty()) out.push_back(',');
                    out += b;
                }
                push_bool(L, true);
                push_string(L, out);
                return 2;
            }
            uint64_t slot = base + (uint64_t)idx * 16;
            if (slot < stack || slot >= slast) return fail("mt.stack: index out of range");
            if (sub == "stackset") {
                char buf[16];
                if (!safe_mem(base + 48, buf, 16)) return fail("mt.stackset: value unreadable");
                memcpy((void*)slot, buf, 16);
                push_bool(L, true);
                push_value(slot);
                return 2;
            }
            push_bool(L, true);
            push_value(slot);
            return 2;
        }
        if (sub == "ncget") {
            // The VM keeps the method's TString on the thread while __namecall
            // runs. Scanning for it and accepting only a string that is also a
            // key in the object's metatable is self-validating: a wrong offset
            // cannot produce a real method name.
            uint64_t mt = 0;
            if (!obj_mt(48, &mt) || !mt) return fail("mt.ncget: no metatable");
            for (size_t off = 0x84; off <= 0xc0; off += 4) {
                uint64_t ts = 0;
                if (!safe_rd64((uint64_t)L + off, &ts) || ts < 0x10000) continue;
                int32_t len = 0;
                if (!safe_mem(ts + TS_LEN, &len, 4) || len <= 0 || len > 64) continue;
                char buf[65];
                if (!safe_mem(ts + TS_DATA, buf, (size_t)len)) continue;
                buf[len] = 0;
                uintptr_t v = 0;
                uint32_t vt = 0;
                int slot = -1;
                if (!mt_lookup(mt, buf, (size_t)len, &v, &vt, &slot)) continue;
                push_bool(L, true);
                push_string(L, std::string(buf, (size_t)len));
                return 2;
            }
            return fail("mt.ncget: no namecall in progress");
        }
        if (sub == "kcount" || sub == "kget" || sub == "kset") {
            uint64_t c = 0;
            if (!func_arg(48, &c)) return fail("mt.kget: function expected");
            uint64_t proto = 0;
            if (!safe_rd64(c + 0x18, &proto) || proto < 0x10000)
                return fail("mt.kget: no proto");
            uint64_t k = 0;
            if (!safe_rd64(proto + 0x60, &k) || !k) return fail("mt.kget: no constants");
            uint32_t sizek = 0;
            if (!safe_mem(proto + 0xa8, &sizek, 4)) return fail("mt.kget: no sizek");
            if (sub == "kcount") {
                push_bool(L, true);
                push_string(L, std::to_string((int)sizek));
                return 2;
            }
            int idx = atoi(arg.c_str());
            if (idx < 1 || (uint32_t)idx > sizek) return fail("mt.kget: index out of range");
            uint64_t slot = k + (uint64_t)(idx - 1) * 16;
            if (sub == "kget") {
                push_bool(L, true);
                push_value(slot);
                return 2;
            }
            char buf[16];
            if (!safe_mem(base + 64, buf, 16)) return fail("mt.kset: unreadable value");
            memcpy((void*)slot, buf, 16);
            push_bool(L, true);
            push_value(base + 64);
            return 2;
        }
        if (sub == "stackget" || sub == "stackset") {
            // CallInfo walking: the array is contiguous between base_ci and
            // end_ci, so the element size is derived, never assumed.
            int level = 1, index = 0;
            sscanf(arg.c_str(), "%d %d", &level, &index);
            if (level < 0) return fail("mt.stackget: bad level");
            // stackget treats index 0 as "whole frame", but stackset computes
            // base_ptr + (index - 1) * 16 unconditionally: index 0 there writes
            // the frame's function TValue, one slot below the register file.
            if (sub == "stackset" && index < 1)
                return fail("mt.stackset: bad index");
            uint64_t ci = 0, base_ci = 0, end_ci = 0;
            uint32_t size_ci = 0;
            if (!L_CI || !L_BASE_CI || !L_END_CI || !L_SIZE_CI)
                return fail("mt.stackget: profile has no CallInfo offsets");
            if (!safe_rd64((uint64_t)((char*)L + L_CI), &ci) ||
                !safe_rd64((uint64_t)((char*)L + L_BASE_CI), &base_ci) ||
                !safe_rd64((uint64_t)((char*)L + L_END_CI), &end_ci) ||
                !safe_mem((uint64_t)((char*)L + L_SIZE_CI), &size_ci, 4) ||
                !ci || !base_ci || !end_ci || !size_ci)
                return fail("mt.stackget: callinfo unreadable");
            // sizeof(CallInfo) is not in the profile, and size_ci does not
            // divide the array span on this build, so the element size is
            // derived: the only candidate in 32..96 that divides both spans and
            // lands `frame` on a valid pointer is used.
            static const uint64_t kSteps[] = {48, 56, 40, 64, 72, 80, 32, 88, 96};
            uint64_t step = 0;
            uint64_t span_ci = ci - base_ci;
            uint64_t span_all = end_ci > base_ci ? end_ci - base_ci : 0;
            for (uint64_t cand : kSteps) {
                if (span_all && span_all % cand) continue;
                if (span_ci % cand) continue;
                step = cand;
                break;
            }
            if (!step) {
                step = (end_ci - base_ci) / size_ci;
                if (step < 16 || step > 0x100) return fail("mt.stackget: bad callinfo size");
            }
            // The yield happens inside the shim, so several frames sit above
            // the caller. Walk back until a frame belongs to the user chunk
            // (source "ollie"), then count `level` from there.
            uint64_t frame = 0;
            {
                uint64_t depth_max = span_ci / step;
                for (uint64_t k = 0; k <= depth_max; ++k) {
                    uint64_t f = ci - k * step;
                    if (f < base_ci) break;
                    uint64_t fp = 0;
                    for (uint64_t off = 0; off + 8 <= step; off += 8) {
                        uint64_t v = 0;
                        if (!safe_rd64(f + off, &v)) break;
                        if (v >= 0x10000 && !(v & 7)) { fp = v; break; }
                    }
                    if (!fp) continue;
                    // func slot then registers; the proto tells us the chunk.
                    for (int adj = 0; adj < 2; ++adj) {
                        uint64_t base_try = fp + (uint64_t)adj * 16;
                        uint64_t func_slot = base_try - 16;
                        uint32_t ftag = 0;
                        uint64_t cl = 0;
                        if (!safe_mem(func_slot + TV_TAG, &ftag, 4)) continue;
                        if (ftag != LUA_TFUNCTION) continue;
                        if (!safe_rd64(func_slot, &cl) || cl < 0x10000) continue;
                        uint64_t proto = 0;
                        if (!safe_rd64(cl + 0x18, &proto) || proto < 0x10000) continue;
                        uint64_t ts = 0;
                        if (!safe_rd64(proto + 0x08, &ts) || ts < 0x10000) continue;
                        int32_t len = 0;
                        if (!safe_mem(ts + TS_LEN, &len, 4) || len <= 0 || len > 64) continue;
                        char buf[65];
                        if (!safe_mem(ts + TS_DATA, buf, (size_t)len)) continue;
                        buf[len] = 0;
                        if (strcmp(buf, "ollie") == 0) { frame = f; break; }
                    }
                    if (frame) break;
                }
            }
            if (!frame) return fail("mt.stackget: caller frame not found");
            if ((uint64_t)(level - 1) * step > frame - base_ci)
                return fail("mt.stackget: level out of range");
            frame -= (uint64_t)(level - 1) * step;
            uint64_t stack = 0, top = 0;
            if (!safe_rd64((uint64_t)((char*)L + L_STACK), &stack) ||
                !safe_rd64((uint64_t)((char*)L + L_TOP), &top))
                return fail("mt.stackget: stack unreadable");
            uint64_t base_ptr = 0;
            for (uint64_t off = 0; off + 8 <= step; off += 8) {
                uint64_t v = 0;
                if (!safe_rd64(frame + off, &v)) break;
                if (v >= stack && v <= top && !(v & 15)) {
                    base_ptr = v;
                    break;
                }
            }
            // The first in-range pointer in a CallInfo is the function slot;
            // registers start one TValue later. A function tag there confirms it.
            if (base_ptr) {
                uint32_t btag = 0xff;
                if (safe_mem(base_ptr + TV_TAG, &btag, 4) && btag == LUA_TFUNCTION &&
                    base_ptr + 16 <= top)
                    base_ptr += 16;
            }
            if (!base_ptr) {
                char msg[256];
                snprintf(msg, sizeof msg,
                         "mt.stackget: no base ci=0x%llx base_ci=0x%llx end_ci=0x%llx "
                         "size_ci=%u step=0x%llx frame=0x%llx stack=0x%llx top=0x%llx",
                         (unsigned long long)ci, (unsigned long long)base_ci,
                         (unsigned long long)end_ci, size_ci,
                         (unsigned long long)step, (unsigned long long)frame,
                         (unsigned long long)stack, (unsigned long long)top);
                push_bool(L, false);
                push_string(L, msg);
                return 2;
            }
            if (sub == "stackget") {
                push_bool(L, true);
                if (index > 0) {
                    uint64_t slot = base_ptr + (uint64_t)(index - 1) * 16;
                    if (slot + 16 > top) return fail("mt.stackget: slot out of range");
                    push_value(slot);
                    return 2;
                }
                // Whole frame: hand the values back and let the shim build the
                // table (creating one here would need a lua_createtable pointer).
                int pushed = 0;
                for (int i = 1; i <= 16; ++i) {
                    uint64_t slot = base_ptr + (uint64_t)(i - 1) * 16;
                    if (slot + 16 > top) break;
                    uint32_t tag = 0xff;
                    if (!safe_mem(slot + TV_TAG, &tag, 4)) break;
                    push_value(slot);
                    ++pushed;
                }
                return 1 + pushed;
            }
            char buf[16];
            if (!safe_mem(base + 48, buf, 16)) return fail("mt.stackset: unreadable value");
            uint64_t slot = base_ptr + (uint64_t)(index - 1) * 16;
            if (slot + 16 > top) return fail("mt.stackset: slot out of range");
            memcpy((void*)slot, buf, 16);
            push_bool(L, true);
            return 2;
        }
        if (sub == "upcount") {
            uint64_t c = 0;
            if (!func_arg(48, &c)) return fail("mt.upcount: function expected");
            uint8_t n = 0;
            if (!safe_u8(c + 0x04, &n)) return fail("mt.upcount: unreadable");
            push_bool(L, true);
            push_string(L, std::to_string((int)n));
            return 2;
        }
        if (sub == "upget" || sub == "upset") {
            uint64_t c = 0;
            if (!func_arg(48, &c)) return fail("mt.upget: function expected");
            int idx = atoi(arg.c_str());
            uint8_t n = 0;
            if (!safe_u8(c + 0x04, &n) || idx < 1 || idx > (int)n)
                return fail("mt.upget: index out of range");
            uint64_t slot = c + 0x20 + (uint64_t)(idx - 1) * 16;
            if (sub == "upget") {
                uint64_t real = 0;
                if (!resolve(slot, &real)) return fail("mt.upget: unreadable upvalue");
                push_bool(L, true);
                push_value(real);
                return 2;
            }
            uint64_t real = 0;
            if (!resolve(slot, &real)) return fail("mt.upset: unreadable upvalue");
            uint64_t src = 0;
            uint32_t stag = 0;
            if (!arg_at(64, &src, &stag)) return fail("mt.upset: value expected");
            char buf[16];
            if (!safe_mem(base + 64, buf, 16)) return fail("mt.upset: unreadable value");
            memcpy((void*)real, buf, 16);
            push_bool(L, true);
            push_value(base + 64);
            return 2;
        }
        return fail("mt: unknown subop");
    }

    if (op == "bc") {
        std::string q, bytes, found;
        stack_string(L, base + 16, q, 512);
        if (!bc_lookup(q, bytes, found)) {
            push_bool(L, false);
            push_string(L, "bytecode: no captured script matches '" + q + "'");
            return 2;
        }
        push_bool(L, true);
        push_string(L, bytes);
        push_string(L, found);
        return 3;
    }
    if (op == "bclist") {
        std::string out;
        pthread_mutex_lock(&g_bc_mu);
        for (auto it = g_bc_cache.rbegin(); it != g_bc_cache.rend(); ++it) {
            out += it->first;
            out.push_back('\n');
            if (out.size() > (1u << 20)) break;
        }
        pthread_mutex_unlock(&g_bc_mu);
        push_bool(L, true);
        push_string(L, out);
        return 2;
    }

    std::string a1, a2;
    stack_string(L, base + 16, a1, 8u << 20);
    // a2 carries the fs payload (path '\n' data) and the HTTP body. The old
    // 512-byte bound silently emptied anything larger, so writefile() opened ""
    // and Infinite Yield's ~2 KB IY_FE.iy save failed with "open failed" --
    // which is its "writefile/readfile is not working" popup.
    stack_string(L, base + 32, a2, 8u << 20);

    if (op == "hook") {
        std::string why;
        if (!do_hook(L, base, why)) {
            push_bool(L, false);
            push_string(L, why);
            return 2;
        }
        push_bool(L, true);
        push_value(L, base + 64);
        return 2;
    }

    if (op == "fs") {
        std::string out, err;
        if (!fs_op(a1, a2, out, err)) {
            push_bool(L, false);
            push_string(L, err);
            return 2;
        }
        push_bool(L, true);
        push_string(L, out);
        return 2;
    }

    if (op == "getrenv") {
        // The globals *table* is lua_State+gt, not the global_State pointer at
        // +g. Pushing the state and tagging it as a table handed Lua a bogus
        // object: indexing it read allocator memory and faulted the client.
        uint64_t g = g_rpc_parent ? rd64((char*)g_rpc_parent + L_GT) : 0;
        if (!g || (g & 7)) {
            push_bool(L, false);
            push_string(L, "getrenv: unavailable");
            return 2;
        }
        push_bool(L, true);
        uint64_t top = rd64((char*)L + L_TOP);
        wr64((void*)top, g);
        uint32_t ttag2 = LUA_TTABLE;
        memcpy((void*)(top + TV_TAG), &ttag2, 4);
        wr64((char*)L + L_TOP, top + 16);
        return 2;
    }

    if (op == "hash") {
        std::string out, err;
        if (!unc::hash_hex(a2, a1, out, err)) {
            push_bool(L, false);
            push_string(L, err);
            return 2;
        }
        push_bool(L, true);
        push_string(L, out);
        return 2;
    }

    if (op == "lz4") {
        // Accept both spellings: the shim sends "decompress:<size>", an older
        // revision sent "d:<size>". A mismatch made lz4decompress() recompress
        // its input, so the round trip silently returned garbage.
        if (a2.compare(0, 11, "decompress:") == 0 || a2.compare(0, 2, "d:") == 0) {
            const char* num = a2[0] == 'd' && a2[1] == ':' ? a2.c_str() + 2 : a2.c_str() + 11;
            size_t want = (size_t)strtoull(num, nullptr, 10);
            std::string out, err;
            if (!unc::lz4_decompress(a1, want, out, err)) {
                push_bool(L, false);
                push_string(L, err);
                return 2;
            }
            push_bool(L, true);
            push_string(L, out);
            return 2;
        }
        push_bool(L, true);
        push_string(L, unc::lz4_compress(a1));
        return 2;
    }

    if (op == "compile") {
        std::string bc, err;
        if (!compile_chunk(a1, bc, err)) {
            push_bool(L, false);
            push_string(L, err);
            return 2;
        }
        push_bool(L, true);
        push_string(L, bc);
        return 2;
    }

    if (op == "http") {
        HttpReply rep;
        std::string err;
        if (!http_fetch(a1, a2, rep, err)) {
            emit("RPC http fail: %s\n", err.c_str());
            push_bool(L, false);
            push_string(L, err);
            return 2;
        }
        emit("RPC http %ld %zu bytes %s\n", rep.status, rep.body.size(), a1.c_str());
        push_bool(L, true);
        push_number(L, (double)rep.status);
        push_string(L, rep.body);
        push_string(L, rep.headers);
        return 4;
    }

    std::string bc, err;
    if (!compile_chunk(a1, bc, err)) {
        emit("RPC %s\n", err.c_str());
        push_bool(L, false);
        push_string(L, err);
        return 2;
    }

    // Push the shim table as the load environment, then drop that slot again so
    // the only thing left on the stack is the closure.
    uint64_t slot = rd64((char*)L + L_TOP);
    if (!slot || !g_shim_env) {
        push_bool(L, false);
        push_string(L, "loadstring: no environment");
        return 2;
    }
    wr64((void*)slot, g_shim_env);
    uint32_t ttag = LUA_TTABLE;
    memcpy((void*)(slot + TV_TAG), &ttag, 4);
    wr64((char*)L + L_TOP, slot + 16);
    uint64_t base2 = rd64((char*)L + L_BASE);
    int idx = (int)((slot - base2) / 16 + 1);
    const char* name = a2.empty() ? "=loadstring" : a2.c_str();
    // Same 280-byte loader guard the job path widens: the client keeps its own
    // limit, this load gets 64 MB while it runs.
    bool widened = set_guard_wide(true);
    int st = ((int (*)(void*, const char*, const char*, size_t, int))p_load)(
        L, name, bc.data(), bc.size(), idx);
    if (widened) set_guard_wide(false);
    uint64_t after = rd64((char*)L + L_TOP);
    if (st != 0 || after < slot + 32) {
        wr64((char*)L + L_TOP, slot);
        push_bool(L, false);
        char sb[64];
        snprintf(sb, sizeof sb, "loadstring: load status %d", st);
        push_string(L, sb);
        return 2;
    }
    // [env][closure] -> [true][closure]: the shim reads (ok, value) off yield.
    wr64((void*)slot, 1);
    uint32_t btag = 1;  // LUA_TBOOLEAN
    memcpy((void*)(slot + TV_TAG), &btag, 4);
    emit("RPC loadstring %zu bytes\n", bc.size());
    return 2;
}

static int resume_with_bridge(void* child, void* parent, int first_nargs = 0) {
    g_rpc_parent = parent;
    int nargs = first_nargs;
    for (int rounds = 0; rounds < 64; rounds++) {
        int st = ((int (*)(void*, void*, int))p_resume)(child, parent, nargs);
        if (st != 1) return st;
        int pushed = rpc_dispatch(child);
        if (pushed < 0) return st;
        nargs = pushed;
    }
    return 1;
}

// ------------------------------------------------------- suspended script jobs
// A chunk that yields on the Roblox scheduler (`wait`, `task.wait`, a
// `:Wait()` signal) comes back from lua_resume with status 1 and no bridge
// request. Nothing else owns that thread: it was created with lua_newthread
// and resumed by this hook, so the client's task scheduler never resumes it.
// Dropping it is what leaves Infinite Yield frozen on its first frame — the
// window shell is built (Cmdbar at IY:166) and everything after the first
// `wait()` never runs: the logo intro, the credits, `execCmd` at IY:5145.
//
// Keep the thread referenced on the client's stack and give it one resume per
// client Lua tick from on_exec. Every resume still goes through
// resume_with_bridge(), so the getgenv/loadstring/HttpGet bridge keeps working.
// A scheduler wait sees one resume argument (0) and no real elapsed time; that
// is enough for init code and for command loops that only use wait() to yield.
struct SuspJob {
    void* child;
    void* parent;
    unsigned id;
    unsigned long ticks;
};
static SuspJob g_susp[4];
static int g_susp_n = 0;
static std::atomic<int> g_resuming{0};
static unsigned g_cur_job = 0;

static void susp_add(void* child, void* parent, unsigned id) {
    if (g_susp_n >= 4) return;
    g_susp[g_susp_n++] = SuspJob{child, parent, id, 0};
    emit("SUSP job %u kept alive on 0x%llx\n", id, (unsigned long long)(uintptr_t)child);
}

static void resume_suspended(void* from) {
    if (g_susp_n == 0) return;
    if (g_pumping.load(std::memory_order_relaxed)) return;
    // A thread belongs to one global_State. Resuming it from a parent in the
    // other VM hands lua_resume a `from` it cannot relate to the child, and the
    // next bridge yield disappears. Only resume on the VM that owns it.
    uint64_t from_gt = L_GT ? rd64((char*)from + L_GT) : 0;
    int expected = 0;
    if (!g_resuming.compare_exchange_strong(expected, 1)) return;
    for (int i = 0; i < g_susp_n; i++) {
        SuspJob j = g_susp[i];
        if (from_gt && L_GT && rd64((char*)j.child + L_GT) != from_gt) continue;
        if (++j.ticks > 4000000UL) {
            emit("SUSP job %u dropped after %lu resumes\n", j.id, j.ticks);
            g_susp[i] = g_susp[--g_susp_n];
            i--;
            continue;
        }
        push_number(j.child, 0.0);
        g_cur_L = j.child;
        int st = resume_with_bridge(j.child, from, 1);
        g_cur_L = nullptr;
        if (st == 1) {
            g_susp[i].ticks = j.ticks;
            continue;
        }
        if (st == 0)
            emit("SUSP job %u done (status 0)\n", j.id);
        else
            emit("SUSP job %u error (status %d): %s\n", j.id, st,
                 read_error(j.child).c_str());
        g_susp[i] = g_susp[--g_susp_n];
        i--;
    }
    g_resuming.store(0);
}

// ------------------------------------------------------------------ shim
// Build a writable per-chunk environment on the child and return its stack
// index (0 on failure). exec/shim.luac creates the table with __index = _G, so
// print/game/Instance still resolve while executor globals stay writable.
static int run_shim(void* child, void* parent) {
    // Re-read every job: the shim is a plain file on disk and it changed more
    // often than the hook did, so caching it per process meant every edit
    // needed a client restart.
    std::string shim;
    {
        FILE* f = fopen(SHIMPATH, "rb");
        if (f) {
            char b[8192];
            size_t n;
            while ((n = fread(b, 1, sizeof b, f)) > 0) shim.append(b, n);
            fclose(f);
        }
    }
    if (shim.empty()) return 0;
    std::string c = shim;
    std::string why = remap_to_wire(c);
    if (!why.empty()) {
        emit("SHIM remap: %s\n", why.c_str());
        return 0;
    }
    int st = ((int (*)(void*, const char*, const char*, size_t, int))p_load)(
        child, "=shim", c.data(), c.size(), 0);
    if (st != 0) {
        emit("SHIM load=%d\n", st);
        return 0;
    }
    int r = resume_with_bridge(child, parent, 0);
    if (r != 0) {
        emit("SHIM resume=%d err=%s\n", r, read_error(child).c_str());
        return 0;
    }

    uint64_t top = rd64((char*)child + L_TOP);
    uint64_t base = rd64((char*)child + L_BASE);
    if (!top || !base || top < base + 16) {
        emit("SHIM stack top=0x%llx base=0x%llx\n",
             (unsigned long long)top, (unsigned long long)base);
        return 0;
    }
    uint64_t tv = top - 16;
    uint32_t tag = 0;
    memcpy(&tag, (void*)(tv + TV_TAG), 4);
    if (tag != LUA_TTABLE) {
        emit("SHIM tag=%u top=0x%llx base=0x%llx\n", tag,
             (unsigned long long)top, (unsigned long long)base);
        return 0;
    }
    // luau_load's env is a stack index counted from L->base, not L->stack.
    int idx = (int)((tv - base) / 16 + 1);
    g_shim_env = rd64((void*)tv);
    emit("SHIM env index=%d tag=%u table=0x%llx\n", idx, tag,
         (unsigned long long)g_shim_env);
    return idx;
}

// Run bytecode on a child thread of the client's own Lua thread.
//
// This is the model native executors use: lua_newthread() creates a thread that
// shares the client's global_State and globals table (luaE_newthread copies
// L->gt into L1->gt), and luau_load(..., env=0) hands that table to the closure.
// So print/game/Instance resolve natively — no borrowed table, no shared state
// across threads. The caller MUST be the client's Lua thread (on_exec); the
// socket thread only builds and queues the job.

// ------------------------------------------------------------ Instance __index
// Roblox gates DataModel:GetService on the calling thread's capabilities, so
// Players / CoreGui / RunService / TweenService come back nil. The shim used to
// answer those with a Lua table standing in for `game`, and that table cannot be
// passed to any engine API that validates an Instance -- which is exactly the
// Arsenal-class failure "invalid argument #3 (Instance expected, got table)".
//
// Keep the real DataModel instead and give it the two members the proxy existed
// for. The DataModel's metatable is a Lua table reached from the userdata
// (Udata::metatable at +0x18), and `__index` is an ordinary field, so this is
// one read, one wrapper closure, one write. Only the DataModel's metatable is
// patched -- every other Instance keeps its own -- so the cost is one Lua call
// on `game.<member>` lookups.
struct MtInfo {
    uintptr_t udata = 0, mt = 0, nodes = 0, index_fn = 0;
    uint32_t index_tag = 0;
    int slot = -1;
    bool ok = false;
};

static bool mt_lookup(uintptr_t tbl, const char* key, size_t klen,
                      uintptr_t* val, uint32_t* vtag, int* slot) {
    if (!tbl || (tbl & 7)) return false;
    uint8_t lsize = 0;
    if (!safe_mem(tbl + 0x04, &lsize, 1) || lsize > 20) return false;
    uint64_t nodes = 0;
    if (!safe_mem(tbl + 0x10, &nodes, 8) || !nodes || (nodes & 7)) return false;
    unsigned n = 1u << lsize;
    for (unsigned i = 0; i < n; i++) {
        uintptr_t node = (uintptr_t)nodes + (uintptr_t)i * 32;
        uint32_t tt = 0;
        if (!safe_mem(node + 28, &tt, 4)) return false;
        if ((tt & 0xf) != LUA_TSTRING) continue;
        uint64_t ts = 0;
        if (!safe_mem(node + 16, &ts, 8) || !ts) continue;
        int32_t len = 0;
        if (!safe_mem(ts + TS_LEN, &len, 4) || len < 0 || (size_t)len != klen) continue;
        char buf[32];
        if (klen > sizeof buf) continue;
        if (!safe_mem(ts + TS_DATA, buf, klen)) continue;
        if (memcmp(buf, key, klen) != 0) continue;
        uint64_t v = 0;
        uint32_t tag = 0;
        if (!safe_mem(node, &v, 8) || !safe_mem(node + TV_TAG, &tag, 4)) return false;
        *val = v; *vtag = tag; *slot = (int)i;
        return true;
    }
    return false;
}

// The wrapper is built in Lua so it can capture the original __index as an
// upvalue and resolve HttpGet through the shim environment it is created in.
static const char* kMtFactory =
    "local orig = ...\n"
    "return function(self, k)\n"
    "    if k == 'HttpGet' or k == 'HttpGetAsync' or k == 'httpget' then\n"
    "        return function(_, url) return HttpGet(url) end\n"
    "    end\n"
    "    if k == 'GetService' then\n"
    "        return function(s, name)\n"
    "            local ok, v = pcall(orig, s, name)\n"
    "            if ok and v ~= nil then return v end\n"
    "            return nil\n"
    "        end\n"
    "    end\n"
    "    return orig(self, k)\n"
    "end\n";

// Read the real DataModel out of the shim environment (`getrenv().game`), walk
// to its metatable, and either report or install the wrapper.
static MtInfo mt_inspect(void* child, void* parent, int envarg, bool install) {
    MtInfo r;
    if (!child || envarg <= 0 || !p_load || !p_resume) return r;
    uint64_t top0 = rd64((char*)child + L_TOP);

    std::string bc, err;
    if (!compile_chunk("return getrenv().game", bc, err)) {
        emit("MT compile: %s\n", err.c_str());
        return r;
    }
    bool widened = set_guard_wide(true);
    int st = ((int (*)(void*, const char*, const char*, size_t, int))p_load)(
        child, "=mtprobe", bc.data(), bc.size(), envarg);
    if (widened) set_guard_wide(false);
    if (st != 0) { emit("MT load=%d %s\n", st, read_error(child).c_str()); return r; }
    st = resume_with_bridge(child, parent);
    if (st != 0) {
        emit("MT resume=%d %s\n", st, read_error(child).c_str());
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    uint64_t top = rd64((char*)child + L_TOP);
    uint32_t tag = 0;
    uint64_t udata = 0;
    if (top < top0 + 16 || !safe_mem(top - 16, &udata, 8) ||
        !safe_mem(top - 16 + TV_TAG, &tag, 4)) {
        emit("MT no result (top=0x%llx top0=0x%llx)\n",
             (unsigned long long)top, (unsigned long long)top0);
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    r.udata = udata;
    // Diagnostic: probe several candidate metatable offsets and report which
    // one looks like a Lua table, plus its string keys.
    for (size_t off = 0x10; off <= 0x40; off += 8) {
        uint64_t cand = 0;
        if (!safe_mem(udata + off, &cand, 8) || !cand || (cand & 7)) continue;
        uint8_t lsize = 0;
        if (!safe_mem(cand + 0x04, &lsize, 1) || lsize > 20) continue;
        uint64_t nodes = 0;
        if (!safe_mem(cand + 0x10, &nodes, 8) || !nodes || (nodes & 7)) continue;
        char keys[200];
        int o = 0, found = 0;
        uintptr_t idxv = 0; uint32_t idxt = 0; int idxs = -1;
        unsigned n = 1u << lsize;
        for (unsigned i = 0; i < n && found < 8; i++) {
            uintptr_t node = (uintptr_t)nodes + (uintptr_t)i * 32;
            uint32_t tt = 0;
            if (!safe_mem(node + 28, &tt, 4)) break;
            if ((tt & 0xf) != LUA_TSTRING) continue;
            uint64_t ts = 0;
            if (!safe_mem(node + 16, &ts, 8) || !ts) continue;
            int32_t len = 0;
            if (!safe_mem(ts + TS_LEN, &len, 4) || len < 0 || len > 24) continue;
            char buf[25];
            if (!safe_mem(ts + TS_DATA, buf, (size_t)len)) continue;
            buf[len] = 0;
            o += snprintf(keys + o, sizeof keys - o, "%s,", buf);
            if (len == 7 && memcmp(buf, "__index", 7) == 0) {
                if (mt_lookup(cand, "__index", 7, &idxv, &idxt, &idxs)) {
                    o += snprintf(keys + o, sizeof keys - o, "[IDX tag=%u]", idxt);
                }
            }
            found++;
        }
        emit("MTD off=0x%zx tbl=0x%llx lsize=%u keys=%s\n", off,
             (unsigned long long)cand, (unsigned)lsize, keys);
    }
    {
        char line[400];
        int o = snprintf(line, sizeof line, "MTU udata=0x%llx", (unsigned long long)udata);
        for (int k = 0; k < 0x40 && o < 330; k += 8) {
            uint64_t v = 0;
            if (!safe_mem(udata + (uint64_t)k, &v, 8)) break;
            o += snprintf(line + o, sizeof line - o, " %llx", (unsigned long long)v);
        }
        emit("%s\n", line);
        uint64_t cand = 0;
        if (safe_mem(udata + 0x18, &cand, 8) && cand) {
            o = snprintf(line, sizeof line, "MTT tbl=0x%llx", (unsigned long long)cand);
            for (int k = 0; k < 0x40 && o < 330; k += 8) {
                uint64_t v = 0;
                if (!safe_mem(cand + (uint64_t)k, &v, 8)) break;
                o += snprintf(line + o, sizeof line - o, " %llx", (unsigned long long)v);
            }
            emit("%s\n", line);
        }
    }
    uint64_t mt = 0;
    if (!safe_mem(udata + 0x18, &mt, 8)) {
        emit("MT udata tag=%u unreadable\n", tag);
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    r.mt = mt;
    uintptr_t v = 0;
    uint32_t vt = 0;
    int slot = -1;
    if (!mt_lookup(mt, "__index", 7, &v, &vt, &slot)) {
        emit("MT udata tag=%u mt=0x%llx no __index\n", tag,
             (unsigned long long)mt);
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    r.index_fn = v;
    r.index_tag = vt;
    r.slot = slot;
    uint8_t lsize = 0;
    safe_mem(mt + 0x04, &lsize, 1);
    uint64_t nodes = 0;
    safe_mem(mt + 0x10, &nodes, 8);
    r.nodes = nodes;
    r.ok = true;
    emit("MT udata=0x%llx tag=%u mt=0x%llx lsize=%u nodes=0x%llx __index slot=%d tag=%u "
         "fn=0x%llx\n",
         (unsigned long long)udata, tag, (unsigned long long)mt, (unsigned)lsize,
         (unsigned long long)nodes, slot, vt, (unsigned long long)v);

    if (!install || vt != 7) { wr64((char*)child + L_TOP, top0); return r; }

    // Build the wrapper on this thread with the shim env, passing the original
    // __index as the factory's argument so it becomes an upvalue.
    std::string fbc;
    if (!compile_chunk(kMtFactory, fbc, err)) {
        emit("MT factory: %s\n", err.c_str());
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    uint64_t top1 = rd64((char*)child + L_TOP);
    widened = set_guard_wide(true);
    st = ((int (*)(void*, const char*, const char*, size_t, int))p_load)(
        child, "=mtwrap", fbc.data(), fbc.size(), envarg);
    if (widened) set_guard_wide(false);
    if (st != 0) {
        emit("MT factory load=%d\n", st);
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    // push the original __index as the single argument
    uint64_t at = rd64((char*)child + L_TOP);
    wr64((void*)at, v);
    uint32_t ftag = 7;
    memcpy((void*)(at + TV_TAG), &ftag, 4);
    wr64((char*)child + L_TOP, at + 16);
    st = resume_with_bridge(child, parent, 1);
    if (st != 0) {
        emit("MT factory resume=%d %s\n", st, read_error(child).c_str());
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    uint64_t top2 = rd64((char*)child + L_TOP);
    uint64_t wrapper = 0;
    uint32_t wtag = 0;
    if (top2 < top1 + 16 || !safe_mem(top2 - 16, &wrapper, 8) ||
        !safe_mem(top2 - 16 + TV_TAG, &wtag, 4) || wtag != 7 || !wrapper) {
        emit("MT wrapper missing tag=%u\n", wtag);
        wr64((char*)child + L_TOP, top0);
        return r;
    }
    // write it into the metatable node that held __index
    uintptr_t node = (uintptr_t)nodes + (uintptr_t)slot * 32;
    memcpy((void*)node, &wrapper, 8);
    uint32_t ntag = 7;
    memcpy((void*)(node + TV_TAG), &ntag, 4);
    uint64_t chk = 0;
    safe_mem(node, &chk, 8);
    emit("MT installed wrapper=0x%llx at node+0x%x readback=0x%llx\n",
         (unsigned long long)wrapper, (unsigned)slot * 32,
         (unsigned long long)chk);
    wr64((char*)child + L_TOP, top0);
    return r;
}

static bool scratch_flag(const char* name) {
    char p[1024];
    snprintf(p, sizeof p, "%s/scratch/%s", app_home(), name);
    FILE* f = fopen(p, "r");
    if (!f) return false;
    fclose(f);
    return true;
}

static Outcome run_on_thread(void* parent, const std::string& src) {
    if (!parent || !p_newthread || !p_load || !p_resume)
        return {false, "hook not armed yet"};
    // Pin the executor to one VM the first time a job runs. The client hosts
    // more than one Luau VM and getgenv() is per VM, so a job that lands on the
    // other one sees an empty environment: IY_LOADED nil, execCmd nil, no
    // window. The first job picks the VM; every later job and every suspended
    // thread sticks to it.
    static int vm_free = -1;
    if (vm_free < 0) {
        vm_free = 0;
        FILE* vf = fopen(sp("scratch/vm_free"), "r");
        if (vf) { vm_free = 1; fclose(vf); }
    }
    if (!vm_free && L_GT && g_vm_pin.load(std::memory_order_relaxed) == 0) {
        uint64_t gt = rd64((char*)parent + L_GT);
        if (gt != 0) {
            g_vm_pin.store(gt, std::memory_order_relaxed);
            emit("VMPIN gt=0x%llx\n", (unsigned long long)gt);
        }
    }
    guard_push();

    {
        FILE* gf = fopen(sp("scratch/gate_mode"), "r");
        int gate = 0;
        if (gf) { if (fscanf(gf, "%d", &gate) != 1) gate = 0; fclose(gf); }
        set_gate(gate);
    }

    std::string chunk = src;
    bool raw = chunk.compare(0, 5, "@RAW\n") == 0;
    if (raw) chunk.erase(0, 5);
    bool noenv = chunk.compare(0, 8, "--@NOENV") == 0;
    if (!noenv && access(sp("scratch/noenv"), F_OK) == 0) noenv = true;
    if (noenv) {
        size_t nl = chunk.find('\n');
        chunk.erase(0, nl == std::string::npos ? chunk.size() : nl + 1);
    }
    if (!raw && is_bytecode(chunk)) {
        std::string why = remap_to_wire(chunk);
        if (!why.empty()) {
            guard_pop();
            return {false, why};
        }
    }

    // lua_newthread pushes the child TValue onto the parent's stack. Record the
    // absolute slot index (stable across stack reallocation) and put the parent
    // back exactly where it was when the guest calls are done.
    uint64_t ptop = rd64((char*)parent + L_TOP);
    uint64_t pstack = rd64((char*)parent + L_STACK);
    // Everything read after the setjmp below must survive a longjmp: the
    // compiler may keep these in caller-saved registers, which the unwinding
    // fault path does not restore. volatile forces them through the stack.
    bool volatile have_idx = pstack && ptop >= pstack && (ptop - pstack) % 16 == 0;
    uint64_t volatile idx = have_idx ? (ptop - pstack) / 16 : 0;

    void* volatile child = nullptr;
    int volatile loaded = -1;
    int volatile resumed = -1;
    bool volatile faulted = false;

    if (sigsetjmp(g_jb, 1) != 0) {
        g_guard = 0;
        g_cur_L = nullptr;
        if (g_guard_wide) set_guard_wide(false);
        faulted = true;
    } else {
        g_guard = 1;
        child = ((void* (*)(void*))p_newthread)(parent);
        // The bytecode limit covers the shim and the user chunk, both far above
        // 280 bytes. Widen it only for this load: the client keeps its own.
        bool widened = set_guard_wide(true);
        if (child) {
            // Roblox gates Instance access on a 64-bit capability mask that
            // luaE_newthread copies from the parent (lua_State+0x38). The
            // console thread's mask denies Players; the sandbox check is
            // "thread caps must not exceed the object's caps", so zero is the
            // permissive value here.
            uint64_t parent_caps = L_CAPS ? rd64((char*)parent + L_CAPS) : 0;
            int caps_mode = 0;
            FILE* cf = fopen(sp("scratch/caps_mode"), "r");
            if (cf) { if (fscanf(cf, "%d", &caps_mode) != 1) caps_mode = 0; fclose(cf); }
            uint64_t caps = parent_caps;
            if (caps_mode == 1) caps = 0;
            else if (caps_mode == 2) caps = ~0ULL;
            if (L_CAPS) wr64((char*)child + L_CAPS, caps);
            emit("CAPS parent=0x%llx mode=%d set=0x%llx\n",
                 (unsigned long long)parent_caps, caps_mode, (unsigned long long)caps);
            // caps_mode 5 — gate-byte probe. The 37 call sites of the
            // per-Instance gate (0x243019a) only call it when either the
            // thread's sandbox byte (L+0x93) or the mask at [[L+0x18]+0x190] is
            // non-zero. Zeroing both on our child makes every one of them fall
            // through without touching a single byte of guest text.
            if (caps_mode == 8) {
                // Try to raise the thread's security identity: the sandbox byte
                // lives in the lua_State next to the capability mask. Log the
                // before/after so a wrong guess is visible, not silent.
                uint64_t w = 0;
                safe_rd64((uint64_t)child + 0x90, &w);
                emit("IDBEFORE 90=%016llx\n", (unsigned long long)w);
                for (uint64_t off = 0x90; off <= 0x98; off++) {
                    uint8_t v8 = 8;
                    memcpy((void*)((uint64_t)child + off), &v8, 1);
                }
                safe_rd64((uint64_t)child + 0x90, &w);
                emit("IDAFTER 90=%016llx\n", (unsigned long long)w);
            }
            if (caps_mode == 5) {
                uint64_t src = 0;
                safe_rd64((uint64_t)child + 0x18, &src);
                {
                    char line[1024];
                    int o = snprintf(line, sizeof line, "CTXD 0x%llx", (unsigned long long)src);
                    for (int k = 0; k < 0x40 && o < 900; k++) {
                        uint64_t v = 0;
                        if (!safe_rd64(src + (uint64_t)k * 8, &v)) break;
                        o += snprintf(line + o, sizeof line - o, " %llx",
                                      (unsigned long long)v);
                    }
                    emit("%s\n", line);
                }
                uint64_t w93 = 0, w190 = 0;
                safe_rd64((uint64_t)child + 0x90, &w93);
                safe_rd64(src + 0x190, &w190);
                emit("GATEBEFORE L93=%02x ctx190=0x%llx\n",
                     (unsigned)((w93 >> 24) & 0xff), (unsigned long long)w190);
                uint8_t z = 0;
                memcpy((void*)((uint64_t)child + 0x93), &z, 1);
                memcpy((void*)(src + 0x190), &z, 1);
                if (safe_rd64((uint64_t)child + 0x90, &w93) &&
                    safe_rd64(src + 0x190, &w190))
                    emit("GATEAFTER L93=%02x ctx190=0x%llx\n",
                         (unsigned)((w93 >> 24) & 0xff), (unsigned long long)w190);
            }
            // caps_mode 6 — the real source of the mask. The capability getter
            // installed at [scriptCtx+0x30] (0x4500bfd) computes
            //   caps = (cache | ~0xff) & [[state+0x48]+0x48] & [*f(state)]
            // so the two masks it ANDs are the only lever that survives the
            // call site re-arming the getter before every check.
            if (caps_mode == 6 || caps_mode == 7) {
                uint64_t Lp = (uint64_t)child;
                uint64_t p48 = 0, m48 = 0, m2 = 0, q = 0;
                safe_rd64(Lp + 0x48, &p48);
                if (p48 > 0x10000 && !(p48 & 7)) safe_rd64(p48 + 0x48, &m48);
                q = ((uint64_t (*)(void*))(g_base + 0x22d2e44))((void*)Lp);
                if (q > 0x10000 && !(q & 7)) safe_rd64(q, &m2);
                emit("CAPSM L=0x%llx p48=0x%llx m48=0x%llx q=0x%llx m2=0x%llx\n",
                     (unsigned long long)Lp, (unsigned long long)p48,
                     (unsigned long long)m48, (unsigned long long)q,
                     (unsigned long long)m2);
                if (caps_mode == 6 && p48 > 0x10000 && m48) {
                    wr64((void*)(p48 + 0x48), ~0ULL);
                    uint64_t chk = 0;
                    safe_rd64(p48 + 0x48, &chk);
                    emit("CAPSM wrote [p48+48] -> 0x%llx\n", (unsigned long long)chk);
                }
                if (caps_mode == 6 && q > 0x10000 && m2) {
                    wr64((void*)q, ~0ULL);
                    uint64_t chk = 0;
                    safe_rd64(q, &chk);
                    emit("CAPSM wrote [q] -> 0x%llx\n", (unsigned long long)chk);
                }
            }
            int envarg = noenv ? 0 : run_shim(child, parent);
            if (!noenv && envarg <= 0) emit("SHIM failed (no env)\n");
            if (!noenv && envarg > 0) {
                if (scratch_flag("mt_cal")) {
                    // Calibrate the LuaTable layout against a table whose
                    // contents are known: the globals table (L->gt).
                    uint64_t g = L_GT ? rd64((char*)parent + L_GT) : 0;
                    if (g) {
                        char line[400];
                        int o = snprintf(line, sizeof line, "CAL gt=0x%llx",
                                         (unsigned long long)g);
                        for (int k = 0; k < 0x40 && o < 330; k += 8) {
                            uint64_t v = 0;
                            if (!safe_mem(g + (uint64_t)k, &v, 8)) break;
                            o += snprintf(line + o, sizeof line - o, " %llx",
                                          (unsigned long long)v);
                        }
                        emit("%s\n", line);
                    }
                }
                static int mt_mode = -1;
                if (mt_mode < 0) {
                    mt_mode = 0;
                    if (scratch_flag("mt_hook")) mt_mode = 2;
                    else if (scratch_flag("mt_probe")) mt_mode = 1;
                }
                if (mt_mode) mt_inspect(child, parent, envarg, mt_mode == 2);
            }
            // luau_load's env argument is a stack index, and the chunk was not
            // picking the table up from it. Write the thread's globals table
            // directly instead: luaE_newthread copies +0x68 from the parent, so
            // this is the only field GETGLOBAL reads.

            loaded = ((int (*)(void*, const char*, const char*, size_t, int))p_load)(
                child, "=ollie", chunk.data(), chunk.size(), envarg);
            if (widened) { set_guard_wide(false); widened = false; }
            if (loaded == 0) {
                static int dumped = 0;
                if (!dumped) {
                    dumped = 1;
                    uint64_t g = rd64((char*)child + L_GLOBAL);
                    if (g) {
                        char line[512];
                        int o = 0;
                        o += snprintf(line + o, sizeof line - o, "GS");
                        for (int k = 0; k < 0x120 && o < 480; k += 8)
                            o += snprintf(line + o, sizeof line - o, " %llx",
                                          (unsigned long long)rd64((void*)(g + k)));
                        emit("%s\n", line);
                    }
                    emit("LS %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                         (unsigned long long)rd64((char*)child + 0x00),
                         (unsigned long long)rd64((char*)child + 0x08),
                         (unsigned long long)rd64((char*)child + 0x10),
                         (unsigned long long)rd64((char*)child + 0x18),
                         (unsigned long long)rd64((char*)child + 0x20),
                         (unsigned long long)rd64((char*)child + 0x28),
                         (unsigned long long)rd64((char*)child + 0x30),
                         (unsigned long long)rd64((char*)child + 0x38),
                         (unsigned long long)rd64((char*)child + 0x40));
                }
                // luau_load installs the Proto's own capability metadata on
                // the thread, overwriting what lua_newthread inherited. Apply
                // the requested mask after load so it survives into resume.
                if (L_CAPS && caps > parent_caps) wr64((char*)child + L_CAPS, caps);
                // Roblox keeps the sandbox capability mask in the Lua context
                // hanging off lua_State+0x18, at context+0x190. It belongs to
                // the VM, not the thread, so it is written in place; the page
                // is heap and always writable.
                // The VM-side gate reads a 64-bit mask from the value it is
                // checking. Try the closure that luau_load just pushed: if the
                // field at +0x38 is the capability mask, granting it makes
                // every check on this chunk pass.
                if (caps_mode == 3) {
                    uint64_t top = rd64((char*)child + L_TOP);
                    if (top > 0x10000) {
                        uint32_t ctag = 0;
                        memcpy(&ctag, (void*)(top - 16 + TV_TAG), 4);
                        uint64_t cl = rd64((void*)(top - 16));
                        if (ctag == 7 && cl > 0x10000 && !(cl & 7)) {
                            emit("CLOSURE 0x%llx f38=0x%llx f18=0x%llx\n",
                                 (unsigned long long)cl,
                                 (unsigned long long)rd64((void*)(cl + 0x38)),
                                 (unsigned long long)rd64((void*)(cl + 0x18)));
                        }
                    }
                }
                uint64_t ctx = 0;
                if (safe_rd64((uint64_t)child + 0x18, &ctx) && ctx > 0x10000 && !(ctx & 7)) {
                    uint64_t v = 0, cache = 0, getter = 0;
                    safe_rd64(ctx + 0x190, &v);
                    safe_rd64(ctx + 0x28, &cache);
                    safe_rd64(ctx + 0x30, &getter);
                    emit("CTX 0x%llx caps=0x%llx cache=0x%llx getter=0x%llx parent_ctx=0x%llx\n",
                         (unsigned long long)ctx, (unsigned long long)v,
                         (unsigned long long)cache, (unsigned long long)getter,
                         (unsigned long long)rd64((char*)parent + 0x18));
                    // caps_mode 4 — capability grant on the data side. Every
                    // sandbox check funnels through 0x2255fee, which compares the
                    // required mask against a cached 64-bit value at
                    // [scriptCtx+0x28] (lazily produced by [scriptCtx+0x30]).
                    // ~0 makes `required & ~cached` zero for every request, so the
                    // raise is never taken and no guest text has to change.
                    if (caps_mode == 4 && getter == 0) {
                        wr64((void*)(ctx + 0x28), ~0ULL);
                        uint64_t chk = 0;
                        if (safe_rd64(ctx + 0x28, &chk))
                            emit("CAPSGRANT ctx=0x%llx cache 0x%llx -> 0x%llx\n",
                                 (unsigned long long)ctx, (unsigned long long)cache,
                                 (unsigned long long)chk);
                    } else if (caps_mode == 4) {
                        emit("CAPSGRANT skipped: getter=0x%llx still armed\n",
                             (unsigned long long)getter);
                    }
                }
                g_cur_L = child;
                resumed = resume_with_bridge(child, parent);
                g_cur_L = nullptr;
            }
        }
        g_guard = 0;
        if (widened) set_guard_wide(false);
    }

    if (have_idx) {
        // A suspended job's thread object lives on this stack. Truncating would
        // let the next collection free a thread that still has to run.
        if (resumed != 1) {
            uint64_t s = rd64((char*)parent + L_STACK);
            if (s) wr64((char*)parent + L_TOP, s + idx * 16);
        }
    }
    guard_pop();

    if (faulted) return {false, "faulted in guest VM"};
    if (!child) return {false, "lua_newthread returned NULL"};
    char b[512];
    if (loaded != 0) {
        snprintf(b, sizeof b, "luau_load -> %d: %s", loaded, read_error(child).c_str());
        return {false, b};
    }
    if (resumed == 0) return {true, "ok (status 0)"};
    if (resumed == 1) {
        susp_add(child, parent, g_cur_job);
        return {true, "yielded (status 1)"};
    }
    snprintf(b, sizeof b, "runtime error (status %d): %s", resumed,
             read_error(child).c_str());
    return {false, b};
}

static void pump(void* parent, const char* why) {
    int expected = 0;
    if (!g_pumping.compare_exchange_strong(expected, 1)) return;

    Pending p{0, std::string()};
    bool have = false;
    pthread_mutex_lock(&g_mu);
    if (!g_pending.empty()) {
        p = g_pending.front();
        g_pending.pop_front();
        have = true;
    }
    g_job_ready.store(g_pending.empty() ? 0 : 1, std::memory_order_relaxed);
    pthread_mutex_unlock(&g_mu);

    if (have && parent) {
        g_pump_active = 1;
        emit("PUMP(%s) job %u %zu bytes\n", why, p.id, p.src.size());
        console_note("---- job %u (%zu bytes) %s ----\n", p.id, p.src.size(), why);
        g_cur_job = p.id;
        Outcome o = run_on_thread(parent, p.src);
        emit("  -> %s %s\n", o.ok ? "OK" : "ERR", o.text.c_str());
        console_note("---- job %u %s: %s ----\n", p.id, o.ok ? "OK" : "ERR", o.text.c_str());
        if (g_cap_flag) {
            g_cap_flag = 0;
            emit("CAPERR mask=0x%llx ra=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx\n",
                 (unsigned long long)g_cap_args[0],
                 (unsigned long long)(g_cap_ra - g_base),
                 (unsigned long long)g_cap_args[1],
                 (unsigned long long)g_cap_args[2],
                 (unsigned long long)g_cap_args[3]);
        }
        publish(p.id, o.ok, o.text);
    }
    g_pump_active = 0;
    g_pumping.store(0, std::memory_order_release);
}

// ------------------------------------------------------------------ detours
[[maybe_unused]] static void remember_state(void* L) {
    if (!L) return;
    g_client_L = L;
    if (!g_load_L) g_load_L = L;
    uint64_t g = rd64((char*)L + L_GLOBAL);
    if (g) {
        g_ref_global = g;
        g_have_state = 1;
    }
}

// Dump the Proto that luau_load just pushed: confirms whether the loader
// rewrites opcode bytes on the way in, and with what table.
// Collect candidate closures from the client's stack right after its load:
// the loader pushed the new closure at the top, and the surrounding frames hold
// the caller's closures too. Only tag-8 values are considered.
[[maybe_unused]] static void capture_env_probe(void* L) {
    if (g_env || g_cand_count) return;
    uint64_t stack = rd64((char*)L + L_STACK);
    uint64_t top = rd64((char*)L + L_TOP);
    if (!stack || !top || top <= stack || (top - stack) > 0x4000) return;
    for (uint64_t tv = top - 16; tv >= stack && g_cand_count < 3; tv -= 16) {
        uint32_t tag = 0;
        memcpy(&tag, (void*)(tv + TV_TAG), 4);
        if (tag != 8) continue;
        uint64_t cl = rd64((void*)tv);
        if (!cl || (cl & 7) || cl < 0x10000) continue;
        bool dup = false;
        for (int k = 0; k < g_cand_count; k++)
            if (g_cand[k] == cl) { dup = true; break; }
        if (!dup) g_cand[g_cand_count++] = cl;
        if (tv < 16) break;
    }
    if (g_cand_count)
        emit("GT %d candidate closure(s), first 0x%llx\n", g_cand_count,
             (unsigned long long)g_cand[0]);
}

extern "C" int on_load(void* L, const char* name, const char* data, size_t size, int env) {
    // Captures the raw client bytecode of every engine-loaded script. The
    // extractor API (bridge op "bc") reads this cache; executor-owned loads
    // (p_load = g_load_tramp) call the original body directly and stay out of
    // the cache. Runs inside the loader thread: bounded copy, bounded cache.
    static long nl = 0;
    bool log_new = false;
    std::string log_name;
    size_t log_size = 0;
    unsigned log_b0 = 0, log_b1 = 0;
    if (name && data && size > 0 && size <= BC_ONE_MAX_BYTES) {
        pthread_mutex_lock(&g_bc_mu);
        bool found = false;
        std::string nm(name);
        for (auto& e : g_bc_cache) {
            if (e.first == nm) {
                g_bc_bytes -= e.second.size();
                e.second.assign(data, size);
                g_bc_bytes += e.second.size();
                found = true;
                break;
            }
        }
        if (!found) {
            std::string blob(data, size);
            if (g_bc_logs < 96) {
                log_new = true;
                log_name = nm;
                log_size = size;
                log_b0 = (unsigned char)data[0];
                log_b1 = size > 1 ? (unsigned char)data[1] : 0;
                ++g_bc_logs;
            }
            g_bc_bytes += blob.size();
            g_bc_cache.emplace_back(std::move(nm), std::move(blob));
        }
        while (g_bc_cache.size() > BC_CACHE_MAX_ENTRIES ||
               g_bc_bytes > BC_CACHE_MAX_BYTES) {
            g_bc_bytes -= g_bc_cache.front().second.size();
            g_bc_cache.pop_front();
        }
        pthread_mutex_unlock(&g_bc_mu);
    }
    if (log_new)
        emit("BCLOAD %s (%zu) %02x%02x\n", log_name.c_str(), log_size, log_b0, log_b1);
    if (nl < 8) emit("LOAD[%ld] %s (%zu)\n", nl, name ? name : "?", size);
    ++nl;
    return ((int (*)(void*, const char*, const char*, size_t, int))g_load_tramp)(
        L, name, data, size, env);
}


// ---------------------------------------------------- capability error tracer
// Roblox raises "The current thread cannot <verb> '<name>' (lacking capability
// '<cap>')" from a C++ formatter that never returns. The stub below records the
// mask and the call site into globals with plain stores (no call, so no ABI
// clobbering) and then runs the original code through a trampoline. The hook
// reports the recorded values after the chunk unwinds.
extern "C" {
uint64_t g_cap_args[6] = {0, 0, 0, 0, 0, 0};
uint64_t g_cap_ra = 0;
int g_cap_flag = 0;
void* g_fmt_tramp = nullptr;
}

extern "C" __attribute__((naked)) void on_cap_error() {
    __asm__ volatile(
        "mov %rdi, g_cap_args+0(%rip)\n\t"
        "mov %rsi, g_cap_args+8(%rip)\n\t"
        "mov %rdx, g_cap_args+16(%rip)\n\t"
        "mov %rcx, g_cap_args+24(%rip)\n\t"
        "mov %r8,  g_cap_args+32(%rip)\n\t"
        "mov (%rsp), %rax\n\t"
        "mov %rax, g_cap_ra(%rip)\n\t"
        "movl $1, g_cap_flag(%rip)\n\t"
        "jmp *g_fmt_tramp(%rip)\n\t");
}

static int patch_site(uintptr_t t, size_t steal, void* target);

static bool install_cap_tracer(uintptr_t base) {
    if (!base || g_fmt_tramp) return false;
    const uintptr_t tgt = base + 0x33a3fa4;
    const size_t steal = 17;
    // Same rule as make_tramp(): never leave a writable+executable page. The
    // guest's W^X loader turns a W+X mapping into EAFNOSUPPORT on every UDP
    // send, so fill the page read-write, then seal it read-exec.
    void* mem = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return false;
    memcpy(mem, (void*)tgt, steal);
    uintptr_t back = (uintptr_t)mem + steal;
    *(uint8_t*)back = 0xFF;
    *(uint8_t*)(back + 1) = 0x25;
    *(uint32_t*)(back + 2) = 0;
    *(uint64_t*)(back + 6) = tgt + steal;
    if (mprotect(mem, 0x1000, PROT_READ | PROT_EXEC) != 0) {
        emit("TRACE mprotect errno=%d\n", errno);
        munmap(mem, 0x1000);
        return false;
    }
    __builtin___clear_cache((char*)mem, (char*)mem + 0x1000);
    g_fmt_tramp = mem;
    return patch_site(tgt, 14, (void*)&on_cap_error) == 0;
}

// ------------------------------------------------------------- resume bridge
// An RPC op can only work when the thread that yielded it is resumed by us.
// Before this detour only the hook's own child thread qualified: a
// `task.spawn` coroutine is resumed by the client's scheduler, so its
// `coroutine.yield("fs", ...)` was handed to SchedulerHostConfig and answered
// nil (or faulted the client with "attempt to call a table value").
//
// lua_resume is the single funnel every resume passes through, ours and the
// scheduler's alike. The detour calls the original, and when the resume comes
// back yielded with the shim's marker it performs the op and resumes the same
// thread with the reply — exactly what resume_with_bridge does for our own
// thread, only at the scheduler's call site.
//
// The marker (a fourth yielded value, see bridge_raw in shim.lua) keeps this
// from ever eating a yield the client itself produced.
static const char kBridgeMarker[] = "ollie.bridge";

// The marker is yielded last (see bridge_raw in shim.lua): the op arity varies
// (mem/ptr carries an extra value), so the fixed position is L->top-16.
static bool rpc_is_marked(void* L) {
    uint64_t base = rd64((char*)L + L_BASE);
    uint64_t top = rd64((char*)L + L_TOP);
    if (!base || !top || top < base + 32) return false;
    std::string m;
    if (!stack_string(L, top - 16, m, 32)) return false;
    return m == kBridgeMarker;
}

extern "C" int on_resume(void* L, void* from, int nargs) {
    auto real = (int (*)(void*, void*, int))g_resume_tramp;
    if (!real) return -1;
    int st = real(L, from, nargs);
    static std::atomic<unsigned> yields{0};
    if (st == 1) {
        uint64_t b = rd64((char*)L + L_BASE);
        uint64_t top = rd64((char*)L + L_TOP);
        char first[48] = {0};
        uint32_t tag = 0;
        if (b && top > b) {
            memcpy(&tag, (void*)(b + TV_TAG), 4);
            if (tag == LUA_TSTRING) {
                uint64_t ts = rd64((void*)b);
                int32_t len = 0;
                if (ts) memcpy(&len, (void*)(ts + TS_LEN), 4);
                if (len > 0 && len < 40) memcpy(first, (void*)(ts + TS_DATA), (size_t)len);
            }
        }
        // Only string-led yields are interesting: the game's own scheduler
        // yields (a boolean request) would otherwise fill the sample.
        if (tag == LUA_TSTRING) {
            unsigned k = yields.fetch_add(1);
            if (k < 40) {
                uint64_t span = top - b;
                char tags[64] = {0};
                int o = 0;
                for (int i = 0; i < 6 && b + (uint64_t)i * 16 + 16 <= top; i++) {
                    uint32_t t = 0;
                    memcpy(&t, (void*)(b + (uint64_t)i * 16 + TV_TAG), 4);
                    o += snprintf(tags + o, sizeof tags - o, "%u,", t);
                }
                emit("RESYIELD n=%u L=0x%llx from=0x%llx first=%s marked=%d span=%llu tags=%s\n",
                     k, (unsigned long long)(uintptr_t)L,
                     (unsigned long long)(uintptr_t)from, first,
                     (int)rpc_is_marked(L), (unsigned long long)span, tags);
            }
        }
    }
    if (st != 1) return st;
    static std::atomic<unsigned> logged{0};
    for (int rounds = 0; rounds < 64; rounds++) {
        if (!rpc_is_marked(L)) return st;
        void* saved = g_rpc_parent;
        // getrenv() reads the resuming thread's globals table. The scheduler
        // thread and the coroutine share one, but a null `from` (top-level
        // resume) still has to answer with the coroutine's own.
        g_rpc_parent = from ? from : L;
        int pushed = rpc_dispatch(L);
        g_rpc_parent = saved;
        if (pushed < 0) return st;
        unsigned n = logged.fetch_add(1);
        if (n < 16) emit("RESBRIDGE op=%d L=0x%llx\n", pushed,
                         (unsigned long long)(uintptr_t)L);
        st = real(L, from, pushed);
        if (st != 1) return st;
    }
    return st;
}

extern "C" void on_exec(void* L) {
    static int off = -1;
    if (off < 0) {
        off = 0;
        FILE* f = fopen(sp("scratch/exec_nop"), "r");
        if (f) { off = 1; fclose(f); }
    }
    if (off) { (void)L; return; }
    static long n = 0;
    ++n;
    if (L) g_client_L = L;
    if ((n % 64) == 1 && L) {
        static uint64_t last = 1;
        uint64_t c = L_CAPS ? rd64((char*)L + L_CAPS) : 0;
        if (c != last) { last = c; emit("THREAD caps=0x%llx L=0x%llx\n",
                                       (unsigned long long)c, (unsigned long long)(uintptr_t)L); }
    }
    dump_table_once();
    if (L) {
        uint64_t gt = L_GT ? rd64((char*)L + L_GT) : 0;
        uint64_t pin = g_vm_pin.load(std::memory_order_relaxed);
        // One access() instead of fopen/fclose. on_exec fires on every client
        // Luau tick; this hook already documented (see find_guest) that stdio
        // allocation churn in a hot path is what broke the client's UDP sends.
        if (access(sp("scratch/vm_free"), F_OK) == 0) pin = 0;
        if (access(sp("scratch/game_vm"), F_OK) == 0) {
            static uint64_t app_gt = 0;
            if (app_gt == 0 && gt != 0) app_gt = gt;
            if (gt == app_gt) return;
        }
        if (pin != 0 && gt != pin) {
            // The pinned VM is the one the executor's globals live in. When the
            // client tears it down (place change, rejoin) another VM keeps
            // ticking and the queue would sit forever. Fail over once the pin
            // has missed long enough; the pinned VM resets the counter on every
            // tick, so a healthy pin never flips.
            if (g_job_ready.load(std::memory_order_relaxed) && ++g_pin_miss > 3000) {
                g_pin_miss.store(0, std::memory_order_relaxed);
                g_vm_pin.store(gt, std::memory_order_relaxed);
                emit("VMPIN gt=0x%llx how=stale (previous 0x%llx)\n",
                     (unsigned long long)gt, (unsigned long long)pin);
                pin = gt;
            }
            if (gt != pin) return;
        } else if (pin != 0) {
            g_pin_miss.store(0, std::memory_order_relaxed);
        }
    }
    if (g_job_ready.load(std::memory_order_relaxed) && L) pump(L, "execute");
    if (L) resume_suspended(L);
    if ((n & 0xfff) == 0) emit("EXEC alive n=%ld\n", n);
}

// Probe: 0x2928600 sits immediately above BytecodeBuilder and has no static
// callers. If the client ever compiles anything, this fires and the return
// chain names the real entry point.
extern "C" void on_probe(void* self) {
    static long n = 0;
    ++n;
    emit("PROBE 0x2928600 fired n=%ld self=%p\n", n, self);
    void* rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    // Walk the caller chain by frame pointer; the first frames are enough.
    // Level 0 is the supported form and forces a frame pointer in this
    // function; level 1 is documented as unsafe, so follow the saved-frame
    // chain instead of asking the compiler to reach into the caller.
    uint64_t* bp = (uint64_t*)__builtin_frame_address(0);
    for (int i = 0; i < 12 && bp; i++) {
        uint64_t ret = bp[1];
        emit("   frame[%d] ret=0x%llx guest+0x%llx\n", i, (unsigned long long)ret,
             (unsigned long long)(g_base && ret >= g_base ? ret - g_base : 0));
        uint64_t next = bp[0];
        if (next <= (uint64_t)bp) break;
        bp = (uint64_t*)next;
    }
    (void)rsp;
}

#define SAVE_ALL                                        \
    "push %rdi\n\t" "push %rsi\n\t" "push %rdx\n\t"     \
    "push %rcx\n\t" "push %r8\n\t"  "push %r9\n\t"      \
    "push %r10\n\t" "push %r11\n\t" "push %rax\n\t"     \
    "sub $0x40, %rsp\n\t"
#define RESTORE_ALL                                     \
    "add $0x40, %rsp\n\t"                               \
    "pop %rax\n\t" "pop %r11\n\t" "pop %r10\n\t"        \
    "pop %r9\n\t"  "pop %r8\n\t"  "pop %rcx\n\t"        \
    "pop %rdx\n\t" "pop %rsi\n\t" "pop %rdi\n\t"

__attribute__((naked)) void hook_load(void) {
    // Epilogue keeps whatever on_load returned in eax instead of restoring the
    // caller's: the loader's status is the return value. No global is used, so
    // concurrent loads on different threads cannot see each other's status.
    __asm__ __volatile__(
        SAVE_ALL
        "mov 0x80(%rsp), %rdi\n\t"
        "mov 0x78(%rsp), %rsi\n\t"
        "mov 0x70(%rsp), %rdx\n\t"
        "mov 0x68(%rsp), %rcx\n\t"
        "mov 0x60(%rsp), %r8\n\t"
        "call on_load\n\t"
        "add $0x48, %rsp\n\t"
        "pop %r11\n\t"
        "pop %r10\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rcx\n\t"
        "pop %rdx\n\t"
        "pop %rsi\n\t"
        "pop %rdi\n\t"
        "ret\n\t"
    );
}
__attribute__((naked)) void hook_exec(void) {
    __asm__ __volatile__(
        SAVE_ALL
        "mov 0x80(%rsp), %rdi\n\t"
        "call on_exec\n\t"
        RESTORE_ALL
        "jmp *g_exec_tramp(%rip)\n\t"
    );
}
__attribute__((naked)) void hook_resume(void) {
    __asm__ __volatile__(
        SAVE_ALL
        "mov 0x80(%rsp), %rdi\n\t"   // lua_State* L
        "mov 0x78(%rsp), %rsi\n\t"   // lua_State* from
        "mov 0x70(%rsp), %rdx\n\t"   // int nargs
        "call on_resume\n\t"
        "add $0x48, %rsp\n\t"
        "pop %r11\n\t"
        "pop %r10\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rcx\n\t"
        "pop %rdx\n\t"
        "pop %rsi\n\t"
        "pop %rdi\n\t"
        "ret\n\t"
    );
}
__attribute__((naked)) void hook_probe(void) {
    __asm__ __volatile__(
        SAVE_ALL
        "mov 0x80(%rsp), %rdi\n\t"
        "call on_probe\n\t"
        RESTORE_ALL
        "jmp *g_probe_tramp(%rip)\n\t"
    );
}

static unsigned char* make_tramp(uintptr_t t, size_t steal) {
    // Never leave a writable+executable page in the process: the guest runs
    // under a W^X loader, and a W+X mapping anywhere makes the client's UDP
    // sends fail with EAFNOSUPPORT. Write it read-write, then seal it read-exec.
    auto* p = (unsigned char*)mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    memcpy(p, (void*)t, steal);
    p[steal] = 0xFF;
    p[steal + 1] = 0x25;
    *(uint32_t*)(p + steal + 2) = 0;
    *(uint64_t*)(p + steal + 6) = (uint64_t)(t + steal);
    if (mprotect(p, 0x1000, PROT_READ | PROT_EXEC) != 0) {
        // A trampoline that cannot be executed is worse than none: every load
        // would fault inside it. The caller treats nullptr as fatal and parks.
        emit("TRAMP mprotect rc=%d errno=%d\n", -1, errno);
        munmap(p, 0x1000);
        return nullptr;
    }
    __builtin___clear_cache((char*)p, (char*)p + 0x1000);
    return p;
}
// Text edits go through a memfd mapped twice: writable at one address and
// executable at the guest's address. Writes to the writable alias are what the
// guest executes, with no protection change and no writable+executable page.
struct OwnedPage { uintptr_t pg; uintptr_t w; };
static OwnedPage g_owned[32];
static int g_owned_n = 0;

static uintptr_t dual_map(uintptr_t pg) {
    for (int i = 0; i < g_owned_n; i++)
        if (g_owned[i].pg == pg) return g_owned[i].w;
    if (g_owned_n >= 32) return 0;

    int fd = (int)syscall(SYS_memfd_create, "ollie-text", 0);
    if (fd < 0) { emit("OWN memfd errno=%d\n", errno); return 0; }
    if (ftruncate(fd, 0x1000) != 0) { close(fd); return 0; }
    void* w = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED) { close(fd); return 0; }
    memcpy(w, (void*)pg, 0x1000);
    void* x = mmap((void*)pg, 0x1000, PROT_READ | PROT_EXEC,
                   MAP_SHARED | MAP_FIXED, fd, 0);
    if (x == MAP_FAILED) {
        emit("OWN exec alias errno=%d pg=0x%llx\n", errno, (unsigned long long)pg);
        munmap(w, 0x1000);
        close(fd);
        return 0;
    }
    close(fd);
    g_owned[g_owned_n].pg = pg;
    g_owned[g_owned_n].w = (uintptr_t)w;
    g_owned_n++;
    return (uintptr_t)w;
}

// Same trick as dual_map, but the replacement page already contains the jump
// before it becomes executable. lua_resume is entered on every coroutine
// resume in the process, so it must never be possible for a thread to see the
// half-written patch: dual_map() copies the untouched page and edit_bytes()
// writes while the guest may be executing there; here the guest only ever sees
// the original page or the finished one.
static bool install_jump(uintptr_t dst, size_t steal, void* target) {
    if (steal < 14 || steal > 32) return false;
    uintptr_t pg = dst & ~0xfffULL;
    size_t off = dst - pg;
    for (int i = 0; i < g_owned_n; i++)
        if (g_owned[i].pg == pg) return false;
    if (g_owned_n >= 32) return false;

    int fd = (int)syscall(SYS_memfd_create, "ollie-jump", 0);
    if (fd < 0) { emit("JUMP memfd errno=%d\n", errno); return false; }
    if (ftruncate(fd, 0x1000) != 0) { close(fd); return false; }
    void* w = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED) { emit("JUMP rw mmap errno=%d\n", errno); close(fd); return false; }
    memcpy(w, (void*)pg, 0x1000);

    uint8_t p[32];
    memset(p, 0x90, sizeof p);
    p[0] = 0xFF;
    p[1] = 0x25;
    *(uint32_t*)(p + 2) = 0;
    *(uint64_t*)(p + 6) = (uint64_t)target;
    memcpy((void*)((uintptr_t)w + off), p, steal);

    void* x = mmap((void*)pg, 0x1000, PROT_READ | PROT_EXEC,
                   MAP_SHARED | MAP_FIXED, fd, 0);
    if (x == MAP_FAILED) {
        emit("JUMP exec alias errno=%d pg=0x%llx\n", errno, (unsigned long long)pg);
        munmap(w, 0x1000);
        close(fd);
        return false;
    }
    close(fd);
    g_owned[g_owned_n].pg = pg;
    g_owned[g_owned_n].w = (uintptr_t)w;
    g_owned_n++;
    emit("JUMP guest+0x%llx -> 0x%llx steal=%zu\n",
         (unsigned long long)(dst - g_base), (unsigned long long)(uintptr_t)target, steal);
    return true;
}

// Originals kept so an edit can be undone: tells apart "modified code runs
// wrong" from "modified code is noticed".
struct EditRecord { uintptr_t dst; uint8_t orig[32]; uint8_t patch[32]; size_t n; };
static EditRecord g_edits[16];
static int g_edit_n = 0;

static void edit_bytes(uintptr_t dst, const void* src, size_t n) {
    uintptr_t pg = dst & ~0xfffULL;
    uintptr_t w = dual_map(pg);
    if (!w) return;
    if (g_edit_n < 16 && n <= 32) {
        g_edits[g_edit_n].dst = w + (dst - pg);
        memcpy(g_edits[g_edit_n].orig, (void*)dst, n);
        memcpy(g_edits[g_edit_n].patch, src, n);
        g_edits[g_edit_n].n = n;
        g_edit_n++;
    }
    memcpy((void*)(w + (dst - pg)), src, n);
    __builtin___clear_cache((char*)pg, (char*)pg + 0x1000);
}

static int patch_site(uintptr_t t, size_t steal, void* target) {
    uintptr_t pg = t & ~0xfffULL;
    if (!dual_map(pg)) return -1;
    uint8_t p[32];
    memset(p, 0x90, sizeof p);
    p[0] = 0xFF;
    p[1] = 0x25;
    *(uint32_t*)(p + 2) = 0;
    *(uint64_t*)(p + 6) = (uint64_t)target;
    edit_bytes(t, p, steal);
    return 0;
}

// Read trap: the changed page is made unreadable and the first reader is
// reported. Whoever touches guest memory on a loop is the thing degrading the
// session; this names it.
static uintptr_t g_trap_pg = 0;
static struct sigaction g_trap_prev;
static int g_trap_hits = 0;

static void on_trap(int sig, siginfo_t* si, void* uc_) {
    uintptr_t a = (uintptr_t)si->si_addr;
    if (!g_trap_pg || a < g_trap_pg || a >= g_trap_pg + 0x1000) {
        // Not ours: hand it straight back to whatever was installed before.
        sigaction(SIGSEGV, &g_trap_prev, nullptr);
        raise(sig);
        return;
    }
    ucontext_t* uc = (ucontext_t*)uc_;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    uintptr_t rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    if (g_trap_hits < 3) {
        g_trap_hits++;
        emit("TRAP reader rip=guest+0x%llx rsp=%p\n",
             (unsigned long long)(rip - g_base), (void*)rsp);
        char line[600];
        int o = snprintf(line, sizeof line, "TRAP bt");
        int n = 0;
        for (int i = 0; i < 256 && n < 10; i++) {
            uint64_t v = 0;
            if (!safe_rd64(rsp + (uint64_t)i * 8, &v)) break;
            if (v > g_base + 0x1000 && v < g_base + 0x6ac1770ULL) {
                o += snprintf(line + o, sizeof line - o, " %llx",
                              (unsigned long long)(v - g_base));
                n++;
            }
        }
        emit("%s\n", line);
    }
    mprotect((void*)g_trap_pg, 0x1000, PROT_READ | PROT_EXEC);
    if (g_trap_hits >= 3) sigaction(SIGSEGV, &g_trap_prev, nullptr);
}

static void arm_trap(uintptr_t pg, uintptr_t base);
static uintptr_t g_trap_pg_arg = 0;
static uintptr_t g_trap_base_arg = 0;

static void* trap_thread(void*) {
    int ms = 30000;
    FILE* f = fopen(sp("scratch/trap_delay_ms"), "r");
    if (f) { if (fscanf(f, "%d", &ms) != 1) ms = 30000; fclose(f); }
    if (ms < 0 || ms > 120000) ms = 30000;
    emit("TRAP thread sleeping %d ms\n", ms);
    usleep((useconds_t)ms * 1000);
    arm_trap(g_trap_pg_arg, g_trap_base_arg);
    return nullptr;
}

static void arm_trap_later(uintptr_t pg, uintptr_t base) {
    g_trap_pg_arg = pg;
    g_trap_base_arg = base;
    pthread_t t;
    pthread_create(&t, nullptr, trap_thread, nullptr);
}

static void arm_trap(uintptr_t pg, uintptr_t base) {
    g_trap_pg = pg;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_trap;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_trap_prev);
    if (mprotect((void*)pg, 0x1000, PROT_NONE) != 0) {
        emit("TRAP mprotect failed errno=%d\n", errno);
        sigaction(SIGSEGV, &g_trap_prev, nullptr);
        return;
    }
    emit("TRAP armed guest+0x%llx\n", (unsigned long long)(pg - base));
}

static void revert_edits(void) {
    for (int i = 0; i < g_edit_n; i++) {
        memcpy((void*)g_edits[i].dst, g_edits[i].orig, g_edits[i].n);
        // Clear the range that was written, not a null range: the old
        // __builtin___clear_cache((char*)0, (char*)0) flushed nothing.
        __builtin___clear_cache((char*)g_edits[i].dst,
                                (char*)g_edits[i].dst + g_edits[i].n);
    }
}

static void reapply_edits(void) {
    for (int i = 0; i < g_edit_n; i++) {
        memcpy((void*)g_edits[i].dst, g_edits[i].patch, g_edits[i].n);
        __builtin___clear_cache((char*)g_edits[i].dst,
                                (char*)g_edits[i].dst + g_edits[i].n);
    }
}

static void* reverter(void*) {
    FILE* f = fopen(sp("scratch/revert_ms"), "r");
    int ms = 0;
    if (f) { if (fscanf(f, "%d", &ms) != 1) ms = 0; fclose(f); }
    if (ms <= 0 || ms > 60000) return nullptr;
    emit("REVERT scheduled in %d ms\n", ms);
    usleep((useconds_t)ms * 1000);
    revert_edits();
    emit("REVERT done\n");

    int again = 0;
    FILE* g = fopen(sp("scratch/reapply_ms"), "r");
    if (g) { if (fscanf(g, "%d", &again) != 1) again = 0; fclose(g); }
    if (again > 0 && again < 120000) {
        emit("REAPPLY in %d ms\n", again);
        usleep((useconds_t)again * 1000);
        reapply_edits();
        emit("REAPPLY done\n");

        int pulse = 0;
        FILE* h = fopen(sp("scratch/pulse_ms"), "r");
        if (h) { if (fscanf(h, "%d", &pulse) != 1) pulse = 0; fclose(h); }
        if (pulse > 0 && pulse < 60000) {
            usleep((useconds_t)pulse * 1000);
            revert_edits();
            emit("PULSE reverted after %d ms\n", pulse);
        }
    }
    return nullptr;
}

// ------------------------------------------------------ transient arming
// The client samples guest memory and degrades its own networking whenever it
// finds a byte that differs from the image, so no patch may stay resident. The
// exec entry is written only while a job is being pumped and the original bytes
// go straight back afterwards.
static uintptr_t g_exec_site = 0;
static uint8_t   g_exec_orig[32];
static size_t    g_exec_len = 0;
static volatile int g_exec_armed = 0;

static void write_text(uintptr_t dst, const void* src, size_t n) {
    uintptr_t pg = dst & ~0xfffULL;
    uintptr_t w = dual_map(pg);
    if (!w) return;
    memcpy((void*)(w + (dst - pg)), src, n);
    __builtin___clear_cache((char*)pg, (char*)pg + 0x1000);
}

static void arm_exec(void) {
    if (!g_exec_site || g_exec_armed) return;
    uint8_t p[32];
    memset(p, 0x90, sizeof p);
    p[0] = 0xFF;
    p[1] = 0x25;
    *(uint32_t*)(p + 2) = 0;
    *(uint64_t*)(p + 6) = (uint64_t)&hook_exec;
    write_text(g_exec_site, p, g_exec_len);
    g_exec_armed = 1;
}

static void disarm_exec(void) {
    if (!g_exec_site || !g_exec_armed) return;
    write_text(g_exec_site, g_exec_orig, g_exec_len);
    g_exec_armed = 0;
}

static void* pulse_thread(void*) {
    int state = 0;            // 0 idle, 1 armed-waiting, 2 pumping
    long waited_us = 0;
    for (;;) {
        if (state == 0) {
            bool pending = g_job_ready.load(std::memory_order_relaxed) || g_susp_n > 0;
            if (pending) {
                if (g_gate_want) set_gate(1);
                if (g_job_ready.load(std::memory_order_relaxed)) {
                    arm_exec();
                    state = 1;
                    waited_us = 0;
                }
            } else if (g_gate_want && g_gate_on) {
                set_gate(0);
            }
        } else if (state == 1) {
            if (g_pump_active) {
                state = 2;
            } else if (waited_us > 300000) {
                disarm_exec();
                if (g_gate_want && g_susp_n == 0) set_gate(0);
                state = 0;
            }
        } else {
            if (!g_pump_active) {
                disarm_exec();
                if (g_susp_n == 0 && g_gate_want) set_gate(0);
                state = 0;
            }
        }
        usleep(500);
        if (state == 1) waited_us += 500;
    }
    return nullptr;
}

// Roblox's luau_load rejects bytecode larger than 280 bytes (cmp esi, 0x118;
// setb). The loader used by real executors patches that immediate to 16 MB; the
// shim and Infinite Yield are both far above 280 bytes. Find the compare inside
// the matched luau_load and widen it once.
// The bytecode loader rejects payloads above 280 bytes unless this immediate is
// widened. Widening it globally changes the path taken by every chunk the
// client loads, including its own join/network scripts, and that shows up as
// UDP sends failing with EAFNOSUPPORT until the session drops. So the page is
// replaced with an anonymous copy: the client keeps 280, and the executor
// widens it only for the two loads it performs itself.
// Sober refuses mprotect(PROT_WRITE) on anything that has been executable, so
// the page is backed by a memfd mapped twice: writable at one address, and
// executable at the address the guest calls. Writing the writable alias changes
// the code the guest runs, with no protection change and no W+X mapping.
static uintptr_t g_guard_w = 0;      // writable alias of the guard page
static size_t    g_guard_off = 0;    // offset of the immediate inside it

static bool set_guard_wide(bool wide) {
    if (!g_guard_site || !g_guard_w) return false;
    uint32_t v = wide ? (64u << 20) : 280u;
    memcpy((void*)(g_guard_w + g_guard_off), &v, 4);
    g_guard_wide = wide ? 1 : 0;
    __builtin___clear_cache((char*)g_guard_page, (char*)g_guard_page + 0x1000);
    return true;
}

static void patch_load_guard(uintptr_t base) {
    if (!base || !g_prof.luau_load) return;
    unsigned char* p = (unsigned char*)(base + g_prof.luau_load);
    for (size_t i = 0; i + 8 < 0x400; i++) {
        size_t immoff = 0;
        if (p[i] == 0x81 && p[i + 1] == 0xFE && p[i + 6] == 0x0F && p[i + 7] == 0x92)
            immoff = i + 2;
        else if (p[i] == 0x48 && p[i + 1] == 0x81 && p[i + 2] == 0xFB &&
                 p[i + 7] == 0x0F && p[i + 8] == 0x92)
            immoff = i + 3;
        else continue;
        uint32_t imm = 0;
        memcpy(&imm, p + immoff, 4);
        if (imm != 280) continue;

        uintptr_t addr = (uintptr_t)(p + immoff);
        uintptr_t pg = addr & ~0xfffULL;

        int fd = (int)syscall(SYS_memfd_create, "ollie-guard", 0);
        if (fd < 0) { emit("GUARD memfd failed errno=%d\n", errno); return; }
        if (ftruncate(fd, 0x1000) != 0) {
            emit("GUARD ftruncate failed errno=%d\n", errno);
            close(fd);
            return;
        }
        void* w = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (w == MAP_FAILED) {
            emit("GUARD rw alias failed errno=%d\n", errno);
            close(fd);
            return;
        }
        memcpy(w, (void*)pg, 0x1000);

        void* x = mmap((void*)pg, 0x1000, PROT_READ | PROT_EXEC,
                       MAP_SHARED | MAP_FIXED, fd, 0);
        if (x == MAP_FAILED) {
            emit("GUARD exec alias failed errno=%d\n", errno);
            munmap(w, 0x1000);
            close(fd);
            return;
        }
        close(fd);

        g_guard_page = pg;
        g_guard_w = (uintptr_t)w;
        g_guard_off = (size_t)(addr - pg);
        g_guard_site = addr;
        uint32_t check = 0;
        memcpy(&check, (void*)addr, 4);
        emit("GUARD memfd page guest+0x%llx imm=%u w=%p\n",
             (unsigned long long)(pg - base), check, w);
        return;
    }
    emit("GUARD cmp r14,280 not found\n");
}


// Locate the guest image by parsing /proc/self/maps with raw syscalls.
// fopen/sscanf here ran 200 times a second from a helper thread while the
// client was still starting, and that stdio allocation traffic is what broke
// its UDP sends (every datagram came back EAFNOSUPPORT until the session
// dropped). A read-only parse of the same file avoids touching the heap.
static bool elf_magic(uintptr_t at) {
    const unsigned char* p = (const unsigned char*)at;
    return p[0] == 0x7F && p[1] == 'E' && p[2] == 'L' && p[3] == 'F';
}

static uintptr_t g_by_size = 0;

static void consider_map_line(char* line) {
    char* p = line;
    char* e = nullptr;
    uintptr_t lo = (uintptr_t)strtoul(p, &e, 16);
    if (e == p || *e != '-') return;
    p = e + 1;
    uintptr_t hi = (uintptr_t)strtoul(p, &e, 16);
    if (e == p) return;
    p = e;
    while (*p == ' ') p++;
    if (*p != 'r') return;
    size_t sz = (size_t)(hi - lo);
    if (sz < (40u << 20) || sz > (400u << 20)) return;

    // Field order is "address perms offset dev inode pathname". The offset is
    // the field after perms; parsing the device instead left `off` non-zero for
    // every file-backed mapping and made the libroblox preference unreachable.
    while (*p && *p != ' ') p++;      // perms token end
    while (*p == ' ') p++;
    uintptr_t off = (uintptr_t)strtoul(p, &e, 16);
    if (e == p) return;
    char* path = strchr(p, '/');
    if (path == nullptr) path = strchr(p, '[');

    if (off == 0 && path != nullptr && strstr(path, "libroblox")) {
        static int logged = 0;
        if (logged < 4) { emit("FIND path %s size=%zu\n", path, sz); logged++; }
        g_by_size = lo;
        return;
    }
    if (g_by_size == 0 && sz >= (60u << 20) && sz <= (300u << 20) && elf_magic(lo)) {
        static int logged2 = 0;
        if (logged2 < 4) {
            emit("FIND size candidate %s size=%zu\n", path ? path : "?", sz);
            logged2++;
        }
        g_by_size = lo;
    }
}

static uintptr_t find_guest() {
    g_by_size = 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
    if (fd < 0) return 0;
    static char buf[65536];
    size_t len = 0;
    for (;;) {
        ssize_t r = (ssize_t)syscall(SYS_read, fd, buf + len, sizeof(buf) - len - 1);
        if (r <= 0) break;
        len += (size_t)r;
        buf[len] = 0;
        char* start = buf;
        char* nl;
        while ((nl = strchr(start, '\n')) != nullptr) {
            *nl = 0;
            consider_map_line(start);
            start = nl + 1;
        }
        size_t rem = strlen(start);
        if (rem + 1 >= sizeof buf) rem = 0;   // pathological line: drop it
        memmove(buf, start, rem);
        len = rem;
        if (g_by_size) break;
    }
    syscall(SYS_close, fd);
    return g_by_size;
}

static std::string read_build_id(uintptr_t base) {
    const unsigned char* e = (const unsigned char*)base;
    if (!base || memcmp(e, "\x7f" "ELF", 4) != 0 || e[4] != 2 || e[5] != 1) return "";
    uint64_t phoff = 0;
    uint16_t phentsize = 0, phnum = 0;
    memcpy(&phoff, e + 0x20, 8);
    memcpy(&phentsize, e + 0x36, 2);
    memcpy(&phnum, e + 0x38, 2);
    if (phentsize < 56 || phnum == 0 || phnum > 128 || phoff > 0x100000) return "";
    for (uint16_t i = 0; i < phnum; i++) {
        const unsigned char* p = e + phoff + (uint64_t)i * phentsize;
        uint32_t type = 0;
        memcpy(&type, p, 4);
        if (type != 4) continue;  // PT_NOTE
        uint64_t off = 0, filesz = 0;
        memcpy(&off, p + 8, 8);
        memcpy(&filesz, p + 32, 8);
        if (off > 0x200000) continue;
        if (filesz > 0x10000) filesz = 0x10000;
        const unsigned char* note = e + off;
        uint64_t pos = 0;
        while (pos + 12 <= filesz) {
            uint32_t namesz = 0, descsz = 0, ntype = 0;
            memcpy(&namesz, note + pos, 4);
            memcpy(&descsz, note + pos + 4, 4);
            memcpy(&ntype, note + pos + 8, 4);
            pos += 12;
            uint64_t namepad = (namesz + 3) & ~3ULL;
            uint64_t descpad = (descsz + 3) & ~3ULL;
            if (pos + namepad + descsz > filesz) break;
            if (ntype == 3 && namesz >= 3 && memcmp(note + pos, "GNU", 3) == 0) {
                static const char* h = "0123456789abcdef";
                std::string hex;
                for (uint32_t k = 0; k < descsz && k < 64; k++) {
                    unsigned char b = note[pos + namepad + k];
                    hex.push_back(h[b >> 4]);
                    hex.push_back(h[b & 15]);
                }
                return hex;
            }
            pos += namepad + descpad;
        }
    }
    return "";
}

static bool load_profile(const std::string& build_id) {
    if (build_id.empty()) {
        emit("PROFILE no build id in the mapped ELF\n");
        return false;
    }
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ini", PROFDIR, build_id.c_str());
    FILE* f = fopen(path, "r");
    if (!f) {
        emit("PROFILE missing %s\n", path);
        return false;
    }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char* key = line;
        while (*key == ' ' || *key == '\t') key++;
        char* ke = key + strlen(key);
        while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t' || ke[-1] == '\r' || ke[-1] == '\n'))
            *--ke = 0;
        char* val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;
        unsigned long long v = strtoull(val, nullptr, 0);
        if (!strcmp(key, "luau_load")) g_prof.luau_load = (uintptr_t)v;
        else if (!strcmp(key, "lua_resume")) g_prof.lua_resume = (uintptr_t)v;
        else if (!strcmp(key, "lua_newthread")) g_prof.lua_newthread = (uintptr_t)v;
        else if (!strcmp(key, "lua_newstate")) g_prof.lua_newstate = (uintptr_t)v;
        else if (!strcmp(key, "luau_execute")) g_prof.luau_execute = (uintptr_t)v;
        else if (!strcmp(key, "allocator")) g_prof.allocator = (uintptr_t)v;
        else if (!strcmp(key, "dispatch_table")) g_prof.dispatch_table = (uintptr_t)v;
        else if (!strcmp(key, "pushlstring") || !strcmp(key, "lua_pushlstring"))
            g_prof.pushlstring = (uintptr_t)v;
        else if (!strcmp(key, "l_global")) L_GLOBAL = (size_t)v;
        else if (!strcmp(key, "l_stack")) L_STACK = (size_t)v;
        else if (!strcmp(key, "l_stack_last")) L_STACK_LAST = (size_t)v;
        else if (!strcmp(key, "l_top")) L_TOP = (size_t)v;
        else if (!strcmp(key, "l_base")) L_BASE = (size_t)v;
        else if (!strcmp(key, "l_gt")) L_GT = (size_t)v;
        else if (!strcmp(key, "l_ci")) L_CI = (size_t)v;
        else if (!strcmp(key, "l_base_ci")) L_BASE_CI = (size_t)v;
        else if (!strcmp(key, "l_end_ci")) L_END_CI = (size_t)v;
        else if (!strcmp(key, "l_size_ci")) L_SIZE_CI = (size_t)v;
        else if (!strcmp(key, "opcode_multiplier")) kWireMul = (unsigned)v;
        else if (!strcmp(key, "cap_raise")) g_cap_raise = (uintptr_t)v;
        else if (!strcmp(key, "cap_gate_inst")) g_cap_gate_inst = (uintptr_t)v;
        else if (!strcmp(key, "cap_gate_parallel")) g_cap_gate_parallel = (uintptr_t)v;
        else if (!strcmp(key, "cap_gate_vm")) g_cap_gate_vm = (uintptr_t)v;
        else if (!strcmp(key, "cap_method_branch1")) g_cap_method_b1 = (uintptr_t)v;
        else if (!strcmp(key, "cap_method_branch2")) g_cap_method_b2 = (uintptr_t)v;
    }
    fclose(f);
    if (!g_prof.luau_load || !g_prof.lua_resume || !g_prof.lua_newthread ||
        !g_prof.luau_execute) {
        emit("PROFILE %s: missing VM RVAs\n", build_id.c_str());
        return false;
    }
    if (!L_GLOBAL || !L_STACK || !L_TOP || !L_BASE || !L_GT) {
        emit("PROFILE %s: missing lua_State offsets\n", build_id.c_str());
        return false;
    }
    emit("PROFILE %s load=0x%llx newthread=0x%llx resume=0x%llx exec=0x%llx "
         "L(g=%zu s=%zu t=%zu b=%zu gt=%zu) opmul=%u\n",
         build_id.c_str(), (unsigned long long)g_prof.luau_load,
         (unsigned long long)g_prof.lua_newthread,
         (unsigned long long)g_prof.lua_resume,
         (unsigned long long)g_prof.luau_execute,
         L_GLOBAL, L_STACK, L_TOP, L_BASE, L_GT, kWireMul);
    return true;
}

// ------------------------------------------------------------------ server
static void serve(int fd) {
    for (;;) {
        uint32_t len = 0;
        if (!read_full(fd, &len, 4)) return;
        if (len > (8u << 20)) return;
        std::string src(len, '\0');
        if (len && !read_full(fd, &src[0], len)) return;

        uint32_t id;
        pthread_mutex_lock(&g_mu);
        id = g_next_id++;
        g_pending.push_back(Pending{id, std::move(src)});
        g_job_ready.store(1, std::memory_order_release);
        pthread_mutex_unlock(&g_mu);

        // The socket thread never touches the VM. The job is pumped from
        // on_exec, on the client's own Lua thread, where lua_newthread() gives a
        // child that shares the client's globals table.
        Result r{};
        if (!take_result(id, r, 15000)) {
            r.ok = false;
            r.text =
                "timed out after 15 s - the client Lua thread is idle.\n"
                "on_exec only fires while the client runs Luau; wait for the UI\n"
                "to tick (or join a game) and retry.";
        }
        std::string out = r.ok ? ("OK\n" + r.text) : ("ERROR\n" + r.text);
        if (!send_frame(fd, out)) return;
    }
}

static void* accept_thread(void*) {
    emit("SERVE start\n");
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return nullptr;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(6767);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv, (sockaddr*)&a, sizeof a) != 0) {
        emit("bind 127.0.0.1:6767 failed (errno=%d)\n", errno);
        close(srv);
        return nullptr;
    }
    listen(srv, 4);
    emit("LISTEN 127.0.0.1:6767\n");
    for (;;) {
        int c = accept(srv, nullptr, nullptr);
        if (c < 0) continue;
        serve(c);
        close(c);
    }
}

static void* accept_thread(void*);

// A thread created from a preloaded constructor must not be torn down while the
// client is still initialising: pthread_exit at that point unmaps the stack and
// runs teardown against a half-built thread state, and the client's UDP sends
// start coming back EAFNOSUPPORT until the session drops (error 277). Park the
// worker instead; it costs one idle thread for the life of the process.
static void park_forever() {
    for (;;) sleep(3600);
}

// ------------------------------------------------------------- diagnostics
// Step 1: the client's own sendto fails with EAFNOSUPPORT while guest memory
// differs from the image. Log the sockaddr and the caller so the code that
// assembles the endpoint can be named.
typedef ssize_t (*sendto_fn)(int, const void*, size_t, int,
                             const struct sockaddr*, socklen_t);
typedef int (*connect_fn)(int, const struct sockaddr*, socklen_t);
typedef int (*bind_fn)(int, const struct sockaddr*, socklen_t);
typedef ssize_t (*sendmsg_fn)(int, const struct msghdr*, int);

// Repair the corrupted address family.
//
// From ~25 s after any guest page starts differing from the image, every
// sockaddr this process builds carries sa_family = 3 (AF_AX25) instead of
// AF_INET: the game's UDP sends, and libcurl's TCP connects to apis.roblox.com
// (errno 97, "after 0 ms") at the same instant. The kernel rejects each one
// with EAFNOSUPPORT, RakNet retries until the join times out and the client
// disconnects with reason 277.
//
// The address itself is fine - only the two family bytes are wrong - so the
// caller's buffer is copied, the family is set back to AF_INET and the copy is
// used for this call. Nothing else is touched and the caller's memory is not
// modified. The first few repairs log the caller so the writer can be named.
static unsigned long g_rep_n = 0;

static const struct sockaddr* repair_family(const struct sockaddr* addr, socklen_t alen,
                                            const char* what, uintptr_t ra) {
    if (addr == nullptr || alen < 2) return addr;
    const unsigned char* a = (const unsigned char*)addr;
    if (a[0] != 3 || a[1] != 0) return addr;
    static thread_local struct sockaddr_storage fix;
    if (alen > sizeof fix) return addr;
    memcpy(&fix, addr, alen);
    ((unsigned char*)&fix)[0] = 2;
    unsigned long n = ++g_rep_n;
    if (n <= 8 || (n % 5000) == 1)
        emit("FIX %s n=%lu alen=%d ra=0x%llx guest+0x%llx tid=%ld\n", what, n, (int)alen,
             (unsigned long long)ra,
             (unsigned long long)(g_base && ra > g_base ? ra - g_base : 0),
             (long)syscall(SYS_gettid));
    return (const struct sockaddr*)&fix;
}

// Every sendto is classified by (guest return address, sin_family) so the call
// sites that build a good sockaddr and the ones that build a bad one are named
// in a single pass. Each new pair is logged once; the storm itself is folded
// into a counter so 5000 failures a minute cannot flood the log.
struct SendtoKey { uintptr_t site; unsigned fam; unsigned long n; };
static SendtoKey g_st_keys[48];
static int g_st_n = 0;
static unsigned long g_st_bad = 0;

extern "C" __attribute__((visibility("default")))
ssize_t sendto(int fd, const void* buf, size_t len, int flags,
               const struct sockaddr* addr, socklen_t alen) {
    static sendto_fn real = nullptr;
    if (real == nullptr) real = (sendto_fn)dlsym(RTLD_NEXT, "sendto");
    if (real == nullptr) { errno = ENOSYS; return -1; }
    uintptr_t ra = (uintptr_t)__builtin_return_address(0);
    addr = repair_family(addr, alen, "sendto", ra);
    ssize_t r = real(fd, buf, len, flags, addr, alen);
    int saved = errno;

    if (addr != nullptr && alen >= 2) {
        const unsigned char* a = (const unsigned char*)addr;
        unsigned fam = (unsigned)a[0] | ((unsigned)a[1] << 8);
        uintptr_t site = (g_base && ra > g_base) ? ra - g_base : 0;
        int slot = -1;
        for (int i = 0; i < g_st_n; i++)
            if (g_st_keys[i].site == site && g_st_keys[i].fam == fam) { slot = i; break; }
        if (slot < 0 && g_st_n < 48) {
            slot = g_st_n++;
            g_st_keys[slot].site = site;
            g_st_keys[slot].fam = fam;
            g_st_keys[slot].n = 0;
            emit("ST new site=guest+0x%llx fam=%u alen=%d fd=%d r=%zd errno=%d "
                 "bytes=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                 (unsigned long long)site, fam, (int)alen, fd, r, saved,
                 a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7]);
        }
        if (slot >= 0) g_st_keys[slot].n++;
    }

    if (r >= 0 || saved != EAFNOSUPPORT || addr == nullptr) { errno = saved; return r; }

    unsigned long bad = ++g_st_bad;
    if ((bad % 2000) == 1)
        emit("ST bad=%lu pid=%d tid=%ld\n", bad, (int)getpid(), (long)syscall(SYS_gettid));
    if (bad > 12) { errno = saved; return r; }

    struct sockaddr_storage local;
    socklen_t ll = sizeof local;
    int sfam = -1;
    if (getsockname(fd, (struct sockaddr*)&local, &ll) == 0) sfam = local.ss_family;

    const unsigned char* a = (const unsigned char*)addr;
    emit("S1 n=%lu pid=%d tid=%ld sendto fail sockfam=%d peerfam=%d alen=%d ra=guest+0x%llx "
         "bytes=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
         bad, (int)getpid(), (long)syscall(SYS_gettid), sfam, (int)addr->sa_family, (int)alen,
         (unsigned long long)(ra > g_base ? ra - g_base : 0),
         a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],
         a[8],a[9],a[10],a[11],a[12],a[13],a[14],a[15]);

    if (bad <= 3) {
        uintptr_t sp = 0;
        __asm__ volatile("mov %%rsp,%0" : "=r"(sp));
        char line[600];
        int o = snprintf(line, sizeof line, "S1 bt");
        int n = 0;
        for (int i = 0; i < 2048 && n < 12; i++) {
            uint64_t v = 0;
            if (!safe_rd64(sp + (uint64_t)i * 8, &v)) break;
            if (v > g_base + 0x1000 && v < g_base + 0x6ac1770ULL) {
                o += snprintf(line + o, sizeof line - o, " %llx",
                              (unsigned long long)(v - g_base));
                n++;
            }
        }
        emit("%s\n", line);
    }
    errno = saved;
    return r;
}

extern "C" __attribute__((visibility("default")))
int connect(int fd, const struct sockaddr* addr, socklen_t alen) {
    static connect_fn real = nullptr;
    if (real == nullptr) real = (connect_fn)dlsym(RTLD_NEXT, "connect");
    if (real == nullptr) { errno = ENOSYS; return -1; }
    uintptr_t ra = (uintptr_t)__builtin_return_address(0);
    int r = real(fd, repair_family(addr, alen, "connect", ra), alen);
    return r;
}

// bind() needs the same repair. The player client rebuilds its UDP endpoint
// after a place load: `bind(sock, inaddr_any:0)` reaches the kernel with
// sa_family = 3 and fails with EAFNOSUPPORT, the join aborts with
// "Failed to start network client CreatePlayer" and the session dies with
// reason 278 before it can reconnect. Fixing sendto/connect alone leaves every
// new socket unbound, so a client that has loaded a chunk cannot rejoin.
extern "C" __attribute__((visibility("default")))
int bind(int fd, const struct sockaddr* addr, socklen_t alen) {
    static bind_fn real = nullptr;
    if (real == nullptr) real = (bind_fn)dlsym(RTLD_NEXT, "bind");
    if (real == nullptr) { errno = ENOSYS; return -1; }
    uintptr_t ra = (uintptr_t)__builtin_return_address(0);
    return real(fd, repair_family(addr, alen, "bind", ra), alen);
}

extern "C" __attribute__((visibility("default")))
ssize_t sendmsg(int fd, const struct msghdr* msg, int flags) {
    static sendmsg_fn real = nullptr;
    if (real == nullptr) real = (sendmsg_fn)dlsym(RTLD_NEXT, "sendmsg");
    if (real == nullptr) { errno = ENOSYS; return -1; }
    if (msg == nullptr) return real(fd, msg, flags);
    uintptr_t ra = (uintptr_t)__builtin_return_address(0);
    const struct sockaddr* fixed = repair_family((const struct sockaddr*)msg->msg_name,
                                                 (socklen_t)msg->msg_namelen, "sendmsg", ra);
    if (fixed == (const struct sockaddr*)msg->msg_name) return real(fd, msg, flags);
    struct msghdr m = *msg;
    m.msg_name = (void*)fixed;
    return real(fd, &m, flags);
}

// Step 2: name every client thread without touching guest code. Thread entry
// points are resolved against /proc/self/maps so a thread started outside the
// guest image (loader, glibc, Sober stub) is still identified.
typedef int (*pthread_create_fn)(pthread_t*, const pthread_attr_t*,
                                 void* (*)(void*), void*);
typedef int (*pthread_setname_fn)(pthread_t, const char*);

static void mod_of(uintptr_t addr, char* out, size_t n, uintptr_t* off) {
    out[0] = 0;
    *off = 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
    if (fd < 0) return;
    static char buf[65536];
    size_t len = 0;
    for (;;) {
        ssize_t r = (ssize_t)syscall(SYS_read, fd, buf + len, sizeof(buf) - len - 1);
        if (r <= 0) break;
        len += (size_t)r;
        buf[len] = 0;
        char* start = buf;
        char* nl;
        while ((nl = strchr(start, '\n')) != nullptr) {
            *nl = 0;
            uintptr_t lo = (uintptr_t)strtoul(start, nullptr, 16);
            char* dash = strchr(start, '-');
            if (dash) {
                uintptr_t hi = (uintptr_t)strtoul(dash + 1, nullptr, 16);
                if (addr >= lo && addr < hi) {
                    char* slash = strchr(start, '/');
                    snprintf(out, n, "%s", slash ? slash : "(anon)");
                    *off = addr - lo;
                    syscall(SYS_close, fd);
                    return;
                }
            }
            start = nl + 1;
        }
        size_t rem = strlen(start);
        if (rem + 1 >= sizeof buf) rem = 0;
        memmove(buf, start, rem);
        len = rem;
    }
    syscall(SYS_close, fd);
}

extern "C" __attribute__((visibility("default")))
int pthread_create(pthread_t* th, const pthread_attr_t* at,
                   void* (*fn)(void*), void* arg) {
    static pthread_create_fn real = nullptr;
    if (real == nullptr) real = (pthread_create_fn)dlsym(RTLD_NEXT, "pthread_create");
    if (real == nullptr) return EAGAIN;
    static std::atomic<int> logged{0};
    if (logged.load() < 96) {
        logged++;
        char mod[192];
        uintptr_t off = 0;
        mod_of((uintptr_t)fn, mod, sizeof mod, &off);
        emit("S2 thread fn=%p %s+0x%llx caller=%p\n", (void*)fn, mod,
             (unsigned long long)off, __builtin_return_address(0));
    }
    return real(th, at, fn, arg);
}

typedef int (*sigaction_fn)(int, const struct sigaction*, struct sigaction*);

extern "C" __attribute__((visibility("default")))
int sigaction(int signum, const struct sigaction* act, struct sigaction* old) {
    static sigaction_fn real = nullptr;
    if (real == nullptr) real = (sigaction_fn)dlsym(RTLD_NEXT, "sigaction");
    if (real == nullptr) return -1;
    if ((signum == SIGSEGV || signum == SIGBUS) && act != nullptr &&
        act->sa_sigaction != on_tr) {
        struct sigaction mine;
        memset(&mine, 0, sizeof mine);
        mine.sa_sigaction = on_tr;
        mine.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&mine.sa_mask);
        int rc = real(signum, &mine, nullptr);
        if (old) *old = g_app_sa;
        g_app_sa = *act;
        g_app_sa_valid = 1;
        static std::atomic<int> logged{0};
        if (logged.load() < 4) {
            logged++;
            emit("T3 chained client %s handler\n",
                 signum == SIGSEGV ? "SIGSEGV" : "SIGBUS");
        }
        return rc;
    }
    return real(signum, act, old);
}

extern "C" __attribute__((visibility("default")))
int pthread_setname_np(pthread_t th, const char* name) {
    static pthread_setname_fn real = nullptr;
    if (real == nullptr) real = (pthread_setname_fn)dlsym(RTLD_NEXT, "pthread_setname_np");
    if (real == nullptr) return 0;
    static std::atomic<int> logged{0};
    if (logged.load() < 96) {
        logged++;
        emit("S2 name %s\n", name);
    }
    return real(th, name);
}

// ------------------------------------------------------------ read trap
// The page is taken over into our own memfd first, then made unreadable. Only
// after that can the protection be changed again: the guest's own mapping
// carries seals, which is why mprotect on it returns EPERM.
static uintptr_t g_tr_pg = 0;
static struct sigaction g_tr_prev;
static int g_tr_hits = 0;
static int g_tr_armed = 0;

static void chain_to_app(int sig, siginfo_t* si, void* ucv) {
    if (g_app_sa_valid && (g_app_sa.sa_flags & SA_SIGINFO) && g_app_sa.sa_sigaction) {
        struct sigaction mine;
        sigaction(sig, &g_app_sa, &mine);
        g_app_sa.sa_sigaction(sig, si, ucv);
        sigaction(sig, &mine, nullptr);
        return;
    }
    if (g_app_sa_valid && g_app_sa.sa_handler != SIG_DFL &&
        g_app_sa.sa_handler != SIG_IGN) {
        g_app_sa.sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void on_tr(int sig, siginfo_t* si, void* ucv) {
    uintptr_t a = (uintptr_t)si->si_addr;
    if (!g_tr_armed || a < g_tr_pg || a >= g_tr_pg + 0x1000) {
        chain_to_app(sig, si, ucv);
        return;
    }
    ucontext_t* uc = (ucontext_t*)ucv;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    uintptr_t rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    if (g_tr_hits < 6) {
        g_tr_hits++;
        emit("T3 reader rip=guest+0x%llx rsp=%p thr=%ld\n",
             (unsigned long long)(rip - g_base), (void*)rsp,
             (long)syscall(SYS_gettid));
        char line[700];
        int o = snprintf(line, sizeof line, "T3 bt");
        int n = 0;
        for (int i = 0; i < 512 && n < 12; i++) {
            uint64_t v = 0;
            if (!safe_rd64(rsp + (uint64_t)i * 8, &v)) break;
            if (v > g_base + 0x1000 && v < g_base + 0x6ac1770ULL) {
                o += snprintf(line + o, sizeof line - o, " %llx",
                              (unsigned long long)(v - g_base));
                n++;
            }
        }
        emit("%s\n", line);
    }
    mprotect((void*)g_tr_pg, 0x1000, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)g_tr_pg, (char*)g_tr_pg + 0x1000);
    g_tr_armed = 0;
}

static void* trap_keeper(void*) {
    struct sigaction mine;
    memset(&mine, 0, sizeof mine);
    mine.sa_sigaction = on_tr;
    mine.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&mine.sa_mask);
    for (int i = 0; i < 600; i++) {
        if (!g_tr_armed) break;
        struct sigaction old;
        if (sigaction(SIGSEGV, &mine, &old) == 0 && old.sa_sigaction != on_tr) {
            g_app_sa = old;
            g_app_sa_valid = 1;
        }
        usleep(50000);
    }
    return nullptr;
}

static void arm_trap_page(uintptr_t pg) {
    uintptr_t alias = dual_map(pg);
    if (!alias) { emit("T3 dual_map failed\n"); return; }
    g_tr_pg = pg;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_tr;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_tr_prev);
    if (mprotect((void*)pg, 0x1000, PROT_NONE) != 0) {
        emit("T3 mprotect errno=%d\n", errno);
        sigaction(SIGSEGV, &g_tr_prev, nullptr);
        return;
    }
    g_tr_armed = 1;
    pthread_t kt;
    pthread_create(&kt, nullptr, trap_keeper, nullptr);
    emit("T3 armed guest+0x%llx alias=0x%llx\n",
         (unsigned long long)(pg - g_base), (unsigned long long)alias);
}

static void* watcher(void*) {
    emit("WATCH pid=%d\n", (int)getpid());
    {
        FILE* df = fopen(sp("scratch/delay_ms"), "r");
        int ms = 0;
        if (df) { if (fscanf(df, "%d", &ms) != 1) ms = 0; fclose(df); }
        if (ms > 0 && ms < 120000) {
            emit("WATCH delay %d ms\n", ms);
            usleep((useconds_t)ms * 1000);
        }
    }
    if (hook_mode() & 0x40) {
        emit("WATCH idle (mode & 0x40)\n");
        for (;;) sleep(3600);
    }
    for (int i = 0; i < 6000; i++) {
        // No signal guard here: find_guest only reads mappings that
        // /proc/self/maps already reported as readable, and installing
        // process-wide SIGSEGV/SIGBUS/SIGABRT/SIGILL/SIGFPE handlers while the
        // client is starting swallows its own faults.
        uintptr_t b = find_guest();
        if (b) {
            emit("WATCH base=0x%llx\n", (unsigned long long)b);
            g_base = b;
            std::string build = read_build_id(b);
            emit("GUEST base=0x%llx build=%s\n", (unsigned long long)b,
                 build.empty() ? "(unknown)" : build.c_str());
            if (hook_mode() & 0x80) {
                emit("stop after find (mode & 0x80)\n");
                for (;;) sleep(3600);
            }
            if (hook_mode() & 0x8000) {
                unsigned char* q = (unsigned char*)b;
                size_t limit = 0x3000000;
                bool found = false;
                for (size_t pg = 0x10000; pg + 0x2000 < limit; pg += 0x1000) {
                    bool zero = true;
                    for (size_t k = 0; k < 0x1000; k++) {
                        if (q[pg + k] != 0x00) { zero = false; break; }
                    }
                    if (!zero) continue;
                    uintptr_t dst = (uintptr_t)(q + pg + 0x800);
                    uint8_t v = 0xCC;
                    edit_bytes(dst, &v, 1);
                    emit("ZEROPAGE patched guest+0x%llx\n",
                         (unsigned long long)(dst - b));
                    found = true;
                    break;
                }
                if (!found) emit("ZEROPAGE none found\n");
            }
            if (hook_mode() & 0x2000) {
                unsigned char* q = (unsigned char*)b;
                size_t limit = 0x3000000;
                bool found = false;
                uintptr_t inert_dst = 0;
                for (int pass = 0; pass < 3 && !found; pass++) {
                    unsigned char needle = pass == 0 ? 0x90 : (pass == 1 ? 0x00 : 0xCC);
                    size_t want = pass == 2 ? 64 : 96;
                    for (size_t i = 0; i + want + 32 < limit;) {
                        unsigned char* hit = (unsigned char*)memchr(q + i, needle, limit - i);
                        if (!hit) break;
                        size_t at = (size_t)(hit - q);
                        size_t j = at;
                        while (j < at + want + 64 && q[j] == needle) j++;
                        if (j - at >= want) {
                            uintptr_t dst = (uintptr_t)(q + at + want / 2);
                            inert_dst = dst;
                            uint8_t v = 0xCC;
                            edit_bytes(dst, &v, 1);
                            emit("INERT patched guest+0x%llx %02x->cc run=%zu\n",
                                 (unsigned long long)(dst - b), needle, j - at);
                            found = true;
                            break;
                        }
                        i = j + 1;
                    }
                }
                if (!found) emit("INERT no padding run found\n");
                if (found && inert_dst && (hook_mode() & 0x4000))
                    arm_trap_later(inert_dst & ~0xfffULL, b);
            }
            if (!load_profile(build)) {
                emit("refusing to patch without a profile (run tools/aob/aob_dump.py)\n");
                return nullptr;
            }
            const int tmode = hook_mode();
            if (hook_mode() & 0x10000) {
                unsigned char* q = (unsigned char*)b;
                bool done = false;
                for (size_t pg = 0x10000; pg + 0x2000 < 0x3000000ULL && !done; pg += 0x1000) {
                    bool zero = true;
                    for (size_t k = 0; k < 0x1000; k++)
                        if (q[pg + k] != 0x00) { zero = false; break; }
                    if (!zero) continue;
                    arm_trap_page((uintptr_t)(q + pg));
                    done = true;
                }
                if (!done) emit("T3 no zero page\n");
            }
            if (!(tmode & 0x10)) patch_load_guard(b);
            {
                FILE* tf = fopen(sp("scratch/trace_mode"), "r");
                int tm = 0;
                if (tf) { if (fscanf(tf, "%d", &tm) != 1) tm = 0; fclose(tf); }
                if (tm) { install_cap_tracer(b); emit("TRACE on\n"); }
            }
            // The capability gate is patched on demand, not at boot: doing it
            // while the loading screen's CoreScripts are still starting leaves
            // them without the wrappers they expect. scratch/gate_mode = 1
            // applies it before the next chunk runs, 0 restores the compares.
            g_gate_base = b;
            // The gate pages are only writable this early: the guest re-maps
            // its text read-only once loading finishes, after which mprotect
            // fails with EPERM. Apply the capability bypass immediately, but
            // only when scratch/gate_mode asks for it.
            {
                FILE* gf = fopen(sp("scratch/gate_mode"), "r");
                int gate = 0;
                if (gf) { if (fscanf(gf, "%d", &gate) != 1) gate = 0; fclose(gf); }
                // 1 = arm gates only for the duration of a pulse. 2 = arm them
                // now and leave them: the capability gate sites sit in hot VM
                // paths and cannot be rewritten under a running client, so
                // disarming them faults. 0 = never.
                auto map_gate_pages = [&]() {
                    uintptr_t sites[] = {g_cap_raise, g_cap_gate_inst,
                                         g_cap_gate_parallel, g_cap_gate_vm,
                                         g_cap_method_b1, g_cap_method_b2};
                    for (uintptr_t s : sites)
                        if (s) dual_map((b + s) & ~0xfffULL);
                };
                if (gate == 2) {
                    g_gate_want = 0;
                    map_gate_pages();
                    g_gate_base = b;
                    set_gate(1);
                    emit("GATE resident\n");
                } else {
                    g_gate_want = gate ? 1 : 0;
                    emit("GATE deferred to pulse (want=%d)\n", g_gate_want);
                }
                if (g_gate_want) {
                    // Pages must be taken over while the image is still
                    // mappable; after load MAP_FIXED is refused.
                    map_gate_pages();
                }
            }
            uintptr_t lt = b + g_prof.luau_load;
            uintptr_t et = b + g_prof.luau_execute;
            uintptr_t rt = b + g_prof.lua_resume;
            if (!(tmode & 0x20)) {
                size_t steal_load = steal_load_default;
                const unsigned char* lp = (const unsigned char*)lt;
                if (lp[13] == 0x48 && lp[14] == 0x81 && lp[15] == 0xEC)
                    steal_load = 20;
                g_load_tramp = make_tramp(lt, steal_load);
                g_exec_tramp = make_tramp(et, steal_execute);
                // Capture every engine luau_load once the original-prologue
                // trampoline exists. patch_load_guard already owns this page;
                // write the jump into its writable alias so the guard edit and
                // the entry jump share one executable mapping.
                if ((tmode & 1) && g_guard_w && lt >= g_guard_page && lt < g_guard_page + 0x1000) {
                    uint8_t p[32];
                    memset(p, 0x90, sizeof p);
                    p[0] = 0xFF; p[1] = 0x25;
                    *(uint32_t*)(p + 2) = 0;
                    *(uint64_t*)(p + 6) = (uint64_t)(uintptr_t)&hook_load;
                    memcpy((void*)(g_guard_w + (lt - g_guard_page)), p, steal_load);
                    __builtin___clear_cache((char*)g_guard_page,
                                            (char*)g_guard_page + 0x1000);
                    emit("LOADCAP armed at guest+0x%llx steal=%zu\n",
                         (unsigned long long)g_prof.luau_load, steal_load);
                }
                // Only build the resume trampoline; it is installed below once
                // the profile has been validated and the export table is set.
                if (g_prof.lua_resume) g_resume_tramp = make_tramp(rt, steal_resume);
            } else {
                void* m = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (m != MAP_FAILED) {
                    ((unsigned char*)m)[0] = 0x31;  // xor eax,eax
                    ((unsigned char*)m)[1] = 0xC0;
                    ((unsigned char*)m)[2] = 0xC3;  // ret
                    mprotect(m, 0x1000, PROT_READ | PROT_EXEC);
                    __builtin___clear_cache((char*)m, (char*)m + 0x1000);
                    FILE* ef = fopen(sp("scratch/anon_exec_test"), "r");
                    if (ef) {
                        fclose(ef);
                        int (*fn)(void) = (int (*)(void))m;
                        volatile int r = fn();
                        emit("ANONEXEC executed r=%d at %p\n", r, m);
                    }
                }
                g_load_tramp = m;
                g_exec_tramp = m;
            }
            p_resume = (void*)(b + g_prof.lua_resume);
            p_newthread = (void*)(b + g_prof.lua_newthread);
            p_newstate = (void*)(b + g_prof.lua_newstate);
            p_alloc = (void*)(b + g_prof.allocator);
            // lua_pushlstring is the only way to hand a string back to Lua; a
            // wrong address would be a crash, so validate the prologue.
            if (g_prof.pushlstring) {
                const unsigned char* sig = (const unsigned char*)(b + g_prof.pushlstring);
                if (sig[0] == 0x55 && sig[1] == 0x48 && sig[2] == 0x89 && sig[3] == 0xE5) {
                    p_pushlstring = (pushlstring_fn)(b + g_prof.pushlstring);
                    emit("BRIDGE pushlstring=0x%llx\n",
                         (unsigned long long)g_prof.pushlstring);
                } else {
                    emit("BRIDGE pushlstring signature mismatch; bridge off\n");
                }
            } else {
                emit("BRIDGE profile has no pushlstring; HttpGet/loadstring off\n");
            }
            if (!g_load_tramp || !g_exec_tramp) {
                emit("trampoline mmap failed\n");
                park_forever();
            }
            // The exported globals the asm jumps through must be the trampolines.
            p_load = g_load_tramp;
            // Resident lua_resume detour: answers bridge ops from any thread the
            // client resumes (see on_resume). Paged in as a finished patch so no
            // thread can execute a half-written prologue.
            {
                FILE* rf = fopen(sp("scratch/resume_off"), "r");
                bool off = false;
                if (rf) { off = true; fclose(rf); }
                if (g_resume_tramp && !off && g_prof.lua_resume) {
                    if (install_jump(rt, steal_resume, (void*)&hook_resume))
                        emit("RESUME detour armed at guest+0x%llx\n",
                             (unsigned long long)g_prof.lua_resume);
                    else
                        emit("RESUME detour FAILED\n");
                } else {
                    emit("RESUME detour disabled\n");
                }
            }
            {
                FILE* rf = fopen(sp("scratch/revert_ms"), "r");
                if (rf) {
                    fclose(rf);
                    pthread_t rt;
                    pthread_create(&rt, nullptr, reverter, nullptr);
                }
            }
            if (hook_mode() & 0x400) {
                uintptr_t tpg = et & ~0xfffULL;
                uintptr_t alias = dual_map(tpg);
                emit("OWN test et page=%d\n", alias ? 1 : 0);
            }
            const int mode = hook_mode();
            if (!(mode & 0x7)) {
                emit("pid=%d base=0x%llx scanned only (mode %d)\n", (int)getpid(),
                     (unsigned long long)b, mode);
                return nullptr;
            }
            // Save the entry so it can be put back byte-for-byte after every
            // pulse; nothing stays modified.
            g_exec_site = et;
            g_exec_len = steal_execute;
            memcpy(g_exec_orig, (void*)et, steal_execute);
            {
                uintptr_t alias = dual_map(et & ~0xfffULL);
                emit("EXEC page alias=%d\n", alias ? 1 : 0);
            }
            emit("pid=%d base=0x%llx transient arm (mode %d) exec_site=0x%llx\n",
                 (int)getpid(), (unsigned long long)b, mode,
                 (unsigned long long)et);
            if (mode & 2) {
                pthread_t pt;
                pthread_create(&pt, nullptr, pulse_thread, nullptr);
            }
            if (!(mode & 0x8)) park_forever();
            // Only a process that actually carries the guest image may serve:
            // the preload is inherited by the flatpak wrapper and the shell, and
            // whichever process binds first would otherwise answer for the rest.
            pthread_t t;
            pthread_create(&t, nullptr, accept_thread, nullptr);
            pthread_t tap;
            pthread_create(&tap, nullptr, log_tap, nullptr);
            park_forever();
        }
        usleep(5000);
    }
    emit("guest image not found\n");
    return nullptr;
}


// --------------------------------------------------------------- console tap
// Script output is the thing a user wants back after a session, and the
// client's own log is buried in engine noise and rotates on every launch.
// Mirror print/warn/error records into scratch/exec_console.log: one line per
// message, the client's UTC stamp kept, flushed as it arrives, so the file is
// usable after the client is gone. One generation of history is kept.
#define CONSOLE_LOG   sp("scratch/exec_console.log")
#define CONSOLE_LOG_1 sp("scratch/exec_console.1.log")
#define CLIENT_LOG    sp("data/sober/sober_logs/latest.log")

static bool console_line(const char* line, size_t len, std::string& out) {
    static const char* tags[3] = {
        "[FLog::CreatorOutput] ", "[FLog::CreatorWarning] ", "[FLog::CreatorError] "};
    static const char kind[3] = {'O', 'W', 'E'};
    const char* end = line + len;
    for (int t = 0; t < 3; t++) {
        const char* tag = strstr(line, tags[t]);
        if (!tag || tag >= end) continue;
        const char* msg = tag + strlen(tags[t]);
        if (msg > end) return false;
        // "info: Roblox: 2026-11-28T22:52:06.549Z,78.5,23e9a6c0,6,Info [FLog::..."
        const char* ts = strstr(line, "Roblox: ");
        size_t tslen = 0;
        if (ts && ts < tag) {
            ts += 8;
            const char* comma = (const char*)memchr(ts, ',', (size_t)(tag - ts));
            if (comma) tslen = (size_t)(comma - ts);
        }
        out.clear();
        if (tslen) { out.append(ts, tslen); out.push_back(' '); }
        out.push_back(kind[t]);
        out.push_back(' ');
        out.append(msg, (size_t)(end - msg));
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        out.push_back('\n');
        return true;
    }
    return false;
}

static void* log_tap(void*) {
    int out = -1;
    unsigned long long out_size = 0;
    struct stat st;
    if (stat(CONSOLE_LOG, &st) == 0) out_size = (unsigned long long)st.st_size;
    out = (int)syscall(SYS_openat, AT_FDCWD, CONSOLE_LOG,
                       O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (out < 0) return nullptr;
    g_con_fd = out;
    {
        char hdr[96];
        int n = snprintf(hdr, sizeof hdr, "==== exec_console pid=%d\n", (int)getpid());
        if (n > 0) (void)syscall(SYS_write, out, hdr, (size_t)n);
    }

    dev_t ino = 0, dev = 0;
    off_t off = 0;
    std::string pending;
    for (;;) {
        struct stat cs;
        if (stat(CLIENT_LOG, &cs) != 0) { usleep(400000); continue; }
        if (cs.st_dev != dev || cs.st_ino != ino || (off_t)cs.st_size < off) {
            dev = cs.st_dev;
            ino = cs.st_ino;
            off = 0;
            pending.clear();
        }
        if ((off_t)cs.st_size <= off) { usleep(400000); continue; }

        int in = (int)syscall(SYS_openat, AT_FDCWD, CLIENT_LOG, O_RDONLY, 0);
        if (in < 0) { usleep(400000); continue; }
        (void)syscall(SYS_lseek, in, off, SEEK_SET);
        char buf[65536];
        for (;;) {
            ssize_t n = (ssize_t)syscall(SYS_read, in, buf, sizeof buf);
            if (n <= 0) break;
            off += n;
            pending.append(buf, (size_t)n);
            size_t start = 0;
            for (;;) {
                size_t nl = pending.find('\n', start);
                if (nl == std::string::npos) break;
                std::string rec;
                if (console_line(pending.data() + start, nl - start, rec)) {
                    pthread_mutex_lock(&g_con_mu);
                    (void)syscall(SYS_write, out, rec.data(), rec.size());
                    out_size += rec.size();
                    pthread_mutex_unlock(&g_con_mu);
                }
                start = nl + 1;
            }
            if (start) pending.erase(0, start);
            if (pending.size() > (1u << 20)) pending.clear();
        }
        syscall(SYS_close, in);
        if (out_size > (16u << 20)) {
            syscall(SYS_close, out);
            rename(CONSOLE_LOG, CONSOLE_LOG_1);
            out = (int)syscall(SYS_openat, AT_FDCWD, CONSOLE_LOG,
                               O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (out < 0) { g_con_fd = -1; return nullptr; }
            g_con_fd = out;
            out_size = 0;
        }
        usleep(400000);
    }
    return nullptr;
}

static void* watcher(void*);

// Sober 1.8 forks/execs `Main`; a forked child keeps the preload code but not
// the parent's watcher thread. Start one in the child so it can find the guest
// it owns (the parent does not map libroblox).
static void on_fork_child(void) {
    emit("FORK child pid=%d\n", (int)getpid());
    pthread_t t;
    pthread_create(&t, nullptr, watcher, nullptr);
}

__attribute__((constructor)) static void init_hook(void) {
    g_logfd = (int)syscall(SYS_openat, AT_FDCWD, LOGP, O_WRONLY | O_CREAT | O_APPEND, 0644);
    emit("\n==== exec_hook load pid=%d\n", (int)getpid());
    if (hook_mode() == 0) {
        emit("mode 0: constructor only, no threads\n");
        return;
    }
    // TODO(diagnosis): atfork child handler disabled while isolating the
    // sendto/EAFNOSUPPORT storm.
    (void)on_fork_child;
    pthread_t t1;
    pthread_create(&t1, nullptr, watcher, nullptr);
}
