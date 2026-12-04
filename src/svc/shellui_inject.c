// ShellUI audio injection: injects a tiny audio-playing thread into SceShellUI
// so that sceAudioOutOutput actually reaches speakers (standalone payloads lack
// audio routing).  Adapted from onionHEN's libonion_elfldr ptrace primitives.
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <signal.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>

#include <machine/reg.h>

#include <ps5/kernel.h>
#include <ps5/nid.h>

#include "shellui_inject.h"
#include "shellui_overlay.h"
#include <elf.h>

#define PTRACE_AUTHID 0x4800000000010003ULL
#define PAGE_SZ       0x4000

// ---------------------------------------------------------------------------
// internal log helper (uses caller-provided log function)
// ---------------------------------------------------------------------------
static void (*g_log)(const char *, ...);
#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while(0)

// ---------------------------------------------------------------------------
// ptrace wrappers (raw syscall, no libc wrapper)
// ---------------------------------------------------------------------------
static int pt_raw(int req, pid_t pid, caddr_t addr, int data) {
    return (int)syscall(SYS_ptrace, req, pid, addr, data);
}

static int pt_attach(pid_t pid) {
    if (pt_raw(PT_ATTACH, pid, 0, 0) == -1) return -1;
    int st = 0;
    if (waitpid(pid, &st, WUNTRACED) == -1) return -1;
    if (!WIFSTOPPED(st)) { errno = ESRCH; return -1; }
    return 0;
}

static int pt_detach(pid_t pid) {
    return pt_raw(PT_DETACH, pid, 0, 0);
}

static int pt_getregs(pid_t pid, struct reg *r) {
    return pt_raw(PT_GETREGS, pid, (caddr_t)r, 0);
}
static int pt_setregs(pid_t pid, const struct reg *r) {
    return pt_raw(PT_SETREGS, pid, (caddr_t)r, 0);
}
static int pt_getfpregs(pid_t pid, struct fpreg *r) {
    return pt_raw(PT_GETFPREGS, pid, (caddr_t)r, 0);
}
static int pt_setfpregs(pid_t pid, const struct fpreg *r) {
    return pt_raw(PT_SETFPREGS, pid, (caddr_t)r, 0);
}
static int pt_continue(pid_t pid) {
    if (pt_raw(PT_CONTINUE, pid, (caddr_t)1, 0)) return -1;
    return 0;
}
static int pt_step(pid_t pid) {
    if (pt_raw(PT_STEP, pid, (caddr_t)1, 0)) return -1;
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return 0;
}
static int pt_copyin(pid_t pid, const void *buf, intptr_t addr, size_t len) {
    struct ptrace_io_desc iod = {
        .piod_op   = PIOD_WRITE_D,
        .piod_offs = (void *)addr,
        .piod_addr = (void *)buf,
        .piod_len  = len
    };
    return pt_raw(PT_IO, pid, (caddr_t)&iod, 0);
}

// private stack for remote calls: skip red zone, 16-byte aligned entry-8
static uintptr_t pt_entry_rsp(uintptr_t interrupted_rsp) {
    return (interrupted_rsp & ~(uintptr_t)0xf) - (uintptr_t)0x108;
}

// ---------------------------------------------------------------------------
// pt_syscall: execute a syscall in the remote process via single-stepping
// through the target's own `syscall ; ret` gadget.
// ---------------------------------------------------------------------------
static intptr_t g_syscall_gadget; // set once after resolving __error

static long pt_syscall(pid_t pid, int sysno,
                       uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t a4, uint64_t a5, uint64_t a6) {
    struct reg bak, jmp;
    struct fpreg fbak;
    int have_fp;

    if (pt_getregs(pid, &bak)) { L("pt_syscall: getregs failed"); return -1; }
    have_fp = (pt_getfpregs(pid, &fbak) == 0);

    L("pt_syscall: sysno=%d interrupted rip=%#lx rsp=%#lx",
      sysno, (unsigned long)bak.r_rip, (unsigned long)bak.r_rsp);

    memcpy(&jmp, &bak, sizeof jmp);
    jmp.r_rip = g_syscall_gadget;
    jmp.r_rax = sysno;
    uintptr_t entry = pt_entry_rsp((uintptr_t)bak.r_rsp);
    jmp.r_rsp = entry;
    jmp.r_rdi = a1;
    jmp.r_rsi = a2;
    jmp.r_rdx = a3;
    jmp.r_r10 = a4;
    jmp.r_r8  = a5;
    jmp.r_r9  = a6;

    if (pt_setregs(pid, &jmp)) { L("pt_syscall: setregs failed"); return -1; }

    int steps = 0;
    while ((uintptr_t)jmp.r_rsp <= entry) {
        if (steps > 10) {
            L("pt_syscall: stuck after %d steps, rip=%#lx rsp=%#lx",
              steps, (unsigned long)jmp.r_rip, (unsigned long)jmp.r_rsp);
            pt_setregs(pid, &bak);
            if (have_fp) pt_setfpregs(pid, &fbak);
            return -1;
        }
        L("pt_syscall: step %d, rip=%#lx rsp=%#lx",
          steps, (unsigned long)jmp.r_rip, (unsigned long)jmp.r_rsp);
        if (pt_step(pid)) { L("pt_syscall: step failed at step %d", steps); return -1; }
        if (pt_getregs(pid, &jmp)) { L("pt_syscall: getregs after step failed"); return -1; }
        steps++;
    }

    L("pt_syscall: done in %d steps, rax=%#lx", steps, (unsigned long)jmp.r_rax);
    if (have_fp) pt_setfpregs(pid, &fbak);
    pt_setregs(pid, &bak);
    return (long)jmp.r_rax;
}

// ---------------------------------------------------------------------------
// pt_call: call a function in the remote process via PT_CONTINUE + int3.
// trap_addr must point to an int3 (0xCC) byte in executable memory in the
// target process.  It is used as the return address so the function traps
// back to us after completing.
// ---------------------------------------------------------------------------
static intptr_t g_trap_addr; // set by sui_inject after copying stub

static long pt_call(pid_t pid, intptr_t func,
                    uint64_t a1, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5, uint64_t a6) {
    struct reg bak, jmp;
    struct fpreg fbak;
    int have_fp;

    if (pt_getregs(pid, &bak)) return -1;
    have_fp = (pt_getfpregs(pid, &fbak) == 0);

    memcpy(&jmp, &bak, sizeof jmp);
    jmp.r_rip = func;
    uintptr_t entry = pt_entry_rsp((uintptr_t)bak.r_rsp);

    // Push the trap address (int3 in RWX memory) as return address
    jmp.r_rsp = entry - 8;
    uint64_t ret_addr = (uint64_t)g_trap_addr;
    kernel_proc_copyin(pid, &ret_addr, (intptr_t)jmp.r_rsp, 8);

    jmp.r_rdi = a1;
    jmp.r_rsi = a2;
    jmp.r_rdx = a3;
    jmp.r_rcx = a4;
    jmp.r_r8  = a5;
    jmp.r_r9  = a6;

    L("pt_call: func=%#lx rsp=%#lx trap=%#lx",
      (unsigned long)func, (unsigned long)jmp.r_rsp, (unsigned long)g_trap_addr);

    if (pt_setregs(pid, &jmp)) return -1;

    if (pt_continue(pid)) { L("pt_call: continue failed"); return -1; }

    // Wait for SIGTRAP (int3), suppressing other signals
    for (int waits = 0; waits < 50; waits++) {
        int status = 0;
        if (waitpid(pid, &status, 0) == -1) { L("pt_call: waitpid failed"); return -1; }
        if (WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP) break;
        L("pt_call: suppressing sig %d", WIFSTOPPED(status) ? WSTOPSIG(status) : -1);
        pt_raw(PT_CONTINUE, pid, (caddr_t)1, 0);
        if (waits == 49) { L("pt_call: too many signals"); return -1; }
    }

    if (pt_getregs(pid, &jmp)) return -1;
    L("pt_call: returned rax=%#lx", (unsigned long)jmp.r_rax);

    if (have_fp) pt_setfpregs(pid, &fbak);
    pt_setregs(pid, &bak);
    return (long)jmp.r_rax;
}

// ---------------------------------------------------------------------------
// resolve a symbol in the remote process (try handle 0x1 then 0x2001)
// ---------------------------------------------------------------------------
static intptr_t resolve_nid(pid_t pid, uint32_t handle, const char *name) {
    char nid[12];
    nid_encode(name, nid);
    intptr_t a = kernel_dynlib_resolve(pid, handle, nid);
    return a;
}

static intptr_t resolve_any(pid_t pid, const char *name) {
    intptr_t a = resolve_nid(pid, 0x1, name);
    if (a) return a;
    return resolve_nid(pid, 0x2001, name);
}

// ---------------------------------------------------------------------------
// find SceShellUI PID
// ---------------------------------------------------------------------------
static pid_t find_shellui(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) < 0) return -1;
    uint8_t *buf = malloc(len);
    if (!buf) return -1;
    if (sysctl(mib, 4, buf, &len, NULL, 0) < 0) { free(buf); return -1; }
    pid_t found = -1;
    for (uint8_t *p = buf; p < buf + len;) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0) break;
        p += ki->ki_structsize;
        L("proc scan: pid %d comm '%s'", (int)ki->ki_pid, ki->ki_comm);
        if (!strcmp(ki->ki_comm, "SceShellUI") ||
            !strcmp(ki->ki_comm, "SceShellUIMa")) {
            found = ki->ki_pid;
            break;
        }
    }
    free(buf);
    return found;
}

// ---------------------------------------------------------------------------
// The audio stub that runs INSIDE SceShellUI.
//
// All external calls go through function pointers stored in a context struct
// at a known offset from the code.  MUST NOT reference any global data, string
// literals, or PLT/GOT — everything is accessed through the first argument.
//
// Layout in the mapped region:
//   [0 .. stub_sz)                   : stub code (this function's bytes)
//   [stub_sz .. stub_sz+ctx_sz)      : struct sui_stub_ctx (function pointers)
//   [ctx_off+ctx_sz .. ring_off+..)  : struct sui_ring     (PCM ring buffer)
// ---------------------------------------------------------------------------
struct sui_stub_ctx {
    intptr_t ao_init;
    intptr_t ao_open;
    intptr_t ao_output;
    intptr_t ao_close;
    intptr_t ao_set_volume;
    intptr_t usleep_fn;
    intptr_t ring;          // address of sui_ring in ShellUI space
};

// The stub is written as a hand-assembled x86-64 routine so we have total
// control over what bytes land in ShellUI's memory.  No compiler-generated
// GOT/PLT references, no string literals, no globals.
//
// Pseudo-code:
//   void stub(sui_stub_ctx *ctx) {
//       call ctx->ao_init
//       h = call ctx->ao_open(0xFF, 0, 0, 256, 48000, 1)
//       ring = ctx->ring
//       if (h < 0) { ring->handle = h; return; }
//       ring->handle = h;
//       int vols[8] = {0x7FFF x8};
//       if (ctx->ao_set_volume) call ctx->ao_set_volume(h, 3, &vols)
//       loop:
//           if (ring->quit) break
//           if (ring->paused || ring->rd == ring->wr) { usleep(5000); continue }
//           orc = call ctx->ao_output(h, &ring->pcm[rd])
//           if (orc<0) ring->out_err++ else ring->out_ok++
//           ring->rd = (ring->rd+1) % SUI_RING_SLOTS
//       call ctx->ao_close(h)
//   }
//
// Rather than hand-assembling this (error-prone), we write it as C compiled
// to a separate position-independent object via prospero-clang, embed it via
// .incbin, and copy those bytes.  BUT — that's a build complexity we can avoid
// for now: we use the simpler approach of calling remote functions from the
// injector via pt_call, setting up a tiny trampoline that the remote
// pthread_create runs.
//
// Simplest viable stub: a small loop that reads from the ring and calls
// ao_output, with an int3 at the end for stager synchronization.
//
// For the initial implementation, we skip the in-process stub entirely and
// instead keep the audio loop HERE in the injector, feeding data through the
// ring via kernel_proc_copyin.  The only thing running in ShellUI is the
// audio open + output calls, which we do as remote pt_call invocations from
// a dedicated thread in our payload process.
//
// REVISED APPROACH — "remote audio thread":
// We create a small native stub using raw bytes.  The stub is minimal:
//
//   push rbx
//   push r12
//   push r13
//   push r14
//   push r15
//   mov  r12, rdi                 ; r12 = ctx
//   mov  r13, [r12 + 48]          ; r13 = ring
//   call [r12 + 0]                ; ao_init()
//   mov  edi, 0xFF                ; userId
//   xor  esi, esi                 ; type = MAIN
//   xor  edx, edx                 ; index
//   mov  ecx, 256                 ; grain
//   mov  r8d, 48000               ; rate
//   mov  r9d, 1                   ; format (S16LE stereo)
//   call [r12 + 8]                ; ao_open(...)
//   mov  r14d, eax                ; r14 = handle
//   mov  [r13 + 20], eax          ; ring->handle = h
//   test eax, eax
//   js   .done
//   ; set volume: vols[8] = {0x7FFF,...} on stack
//   sub  rsp, 64
//   mov  eax, 0x7FFF
//   mov  rcx, rsp
//   mov  [rcx+0],  eax ; ... (fill 8 ints)
//   ...
//   call [r12+32]  ; ao_set_volume(h, 3, vols)
//   add  rsp, 64
// .loop:
//   mov  eax, [r13+8]            ; ring->quit
//   test eax, eax
//   jnz  .close
//   mov  eax, [r13+16]           ; ring->paused
//   test eax, eax
//   jnz  .sleep
//   mov  eax, [r13+4]            ; ring->rd
//   cmp  eax, [r13+0]            ; ring->wr
//   je   .sleep
//   ; compute &ring->pcm[rd]: offset = 32 + rd * 1024
//   shl  eax, 10
//   lea  rsi, [r13 + rax + 32]
//   mov  edi, r14d
//   call [r12+16]                 ; ao_output(h, pcm)
//   test eax, eax
//   js   .err
//   lock inc dword [r13+24]       ; ring->out_ok++
//   jmp  .adv
// .err:
//   lock inc dword [r13+28]       ; ring->out_err++
// .adv:
//   mov  eax, [r13+4]
//   inc  eax
//   and  eax, 63                  ; % SUI_RING_SLOTS
//   mov  [r13+4], eax
//   jmp  .loop
// .sleep:
//   mov  edi, 5000
//   call [r12+40]                 ; usleep(5000)
//   jmp  .loop
// .close:
//   mov  edi, r14d
//   call [r12+24]                 ; ao_close(h)
// .done:
//   pop  r15
//   pop  r14
//   pop  r13
//   pop  r12
//   pop  rbx
//   ret

static const uint8_t STUB[] = {
    // prologue
    0x53,                               // push rbx
    0x41, 0x54,                         // push r12
    0x41, 0x55,                         // push r13
    0x41, 0x56,                         // push r14
    0x41, 0x57,                         // push r15
    0x49, 0x89, 0xfc,                   // mov r12, rdi          ; ctx
    0x4d, 0x8b, 0x6c, 0x24, 0x30,      // mov r13, [r12+48]     ; ring

    // ao_init()
    0x41, 0xff, 0x14, 0x24,            // call [r12+0]

    // ao_open(0xFF, 0, 0, 256, 48000, 1)
    0xbf, 0xff, 0x00, 0x00, 0x00,      // mov edi, 0xFF
    0x31, 0xf6,                         // xor esi, esi
    0x31, 0xd2,                         // xor edx, edx
    0xb9, 0x00, 0x01, 0x00, 0x00,      // mov ecx, 256
    0x41, 0xb8, 0x80, 0xbb, 0x00, 0x00,// mov r8d, 48000
    0x41, 0xb9, 0x01, 0x00, 0x00, 0x00,// mov r9d, 1
    0x41, 0xff, 0x54, 0x24, 0x08,      // call [r12+8]

    // r14 = handle; ring->handle = h
    0x41, 0x89, 0xc6,                   // mov r14d, eax
    0x41, 0x89, 0x45, 0x14,            // mov [r13+20], eax

    // if (h < 0) goto done
    0x85, 0xc0,                         // test eax, eax
    0x0f, 0x88, 0x00, 0x00, 0x00, 0x00,// js .done (patched below)

    // set volume: build vols[8] on stack
    0x48, 0x83, 0xec, 0x40,            // sub rsp, 64
    0xb8, 0xff, 0x7f, 0x00, 0x00,      // mov eax, 0x7FFF
    0x89, 0x04, 0x24,                   // mov [rsp+0], eax
    0x89, 0x44, 0x24, 0x04,            // mov [rsp+4], eax
    0x89, 0x44, 0x24, 0x08,            // mov [rsp+8], eax
    0x89, 0x44, 0x24, 0x0c,            // mov [rsp+12], eax
    0x89, 0x44, 0x24, 0x10,            // mov [rsp+16], eax
    0x89, 0x44, 0x24, 0x14,            // mov [rsp+20], eax
    0x89, 0x44, 0x24, 0x18,            // mov [rsp+24], eax
    0x89, 0x44, 0x24, 0x1c,            // mov [rsp+28], eax
    // ao_set_volume(h, 3, vols) — skip if fn is NULL
    0x4d, 0x8b, 0x44, 0x24, 0x20,      // mov r8, [r12+32]  ; ao_set_volume ptr
    0x4d, 0x85, 0xc0,                   // test r8, r8
    0x74, 0x0d,                         // jz .skip_vol
    0x44, 0x89, 0xf7,                   // mov edi, r14d
    0xbe, 0x03, 0x00, 0x00, 0x00,      // mov esi, 3
    0x48, 0x89, 0xe2,                   // mov rdx, rsp
    0x41, 0xff, 0xd0,                   // call r8
    // .skip_vol:
    0x48, 0x83, 0xc4, 0x40,            // add rsp, 64

    // .loop:
    0x41, 0x8b, 0x45, 0x08,            // mov eax, [r13+8]   ; quit
    0x85, 0xc0,                         // test eax, eax
    0x0f, 0x85, 0x00, 0x00, 0x00, 0x00,// jnz .close (patched)

    0x41, 0x8b, 0x45, 0x10,            // mov eax, [r13+16]  ; paused
    0x85, 0xc0,                         // test eax, eax
    0x0f, 0x85, 0x00, 0x00, 0x00, 0x00,// jnz .sleep (patched)

    0x41, 0x8b, 0x45, 0x04,            // mov eax, [r13+4]   ; rd
    0x41, 0x3b, 0x45, 0x00,            // cmp eax, [r13+0]   ; wr
    0x0f, 0x84, 0x00, 0x00, 0x00, 0x00,// je .sleep (patched)

    // &ring->pcm[rd]: offset = 32 + rd * 1024
    0xc1, 0xe0, 0x0a,                   // shl eax, 10
    0x48, 0x98,                          // cdqe
    0x49, 0x8d, 0x74, 0x05, 0x20,      // lea rsi, [r13+rax+32]
    0x44, 0x89, 0xf7,                   // mov edi, r14d
    0x41, 0xff, 0x54, 0x24, 0x10,      // call [r12+16]  ; ao_output

    0x85, 0xc0,                         // test eax, eax
    0x78, 0x09,                         // js .err
    0xf0, 0x41, 0xff, 0x45, 0x18,      // lock inc [r13+24]  ; out_ok
    0xeb, 0x05,                         // jmp .adv
    // .err:
    0xf0, 0x41, 0xff, 0x45, 0x1c,      // lock inc [r13+28]  ; out_err

    // .adv:
    0x41, 0x8b, 0x45, 0x04,            // mov eax, [r13+4]
    0xff, 0xc0,                         // inc eax
    0x83, 0xe0, 0x3f,                   // and eax, 63
    0x41, 0x89, 0x45, 0x04,            // mov [r13+4], eax
    0xe9, 0x00, 0x00, 0x00, 0x00,      // jmp .loop (patched)

    // .sleep:
    0xbf, 0xf4, 0x01, 0x00, 0x00,      // mov edi, 500
    0x41, 0xff, 0x54, 0x24, 0x28,      // call [r12+40]  ; usleep
    0xe9, 0x00, 0x00, 0x00, 0x00,      // jmp .loop (patched)

    // .close:
    0x44, 0x89, 0xf7,                   // mov edi, r14d
    0x41, 0xff, 0x54, 0x24, 0x18,      // call [r12+24]  ; ao_close

    // .done:
    0x41, 0x5f,                         // pop r15
    0x41, 0x5e,                         // pop r14
    0x41, 0x5d,                         // pop r13
    0x41, 0x5c,                         // pop r12
    0x5b,                               // pop rbx
    0xc3,                               // ret

    // .trap: (used as int3 landing pad for pt_call return)
    0xcc,                               // int3
};

// We need to patch relative jump offsets in STUB.  Identify byte offsets of
// the 4-byte displacement fields that need patching.  We build a patched copy
// at injection time by computing offsets from label positions.

static void patch_stub(uint8_t *code, size_t sz) {
    // We need to identify positions.  Each `0f 8x NN NN NN NN` or `e9 NN NN NN NN`
    // is a near jump with a 32-bit displacement.  Walk the stub to find them
    // and patch based on the target labels.
    //
    // Label positions (byte offsets in STUB):
    // We'll compute them by walking the opcodes.
    // For robustness, we scan for the placeholder 00 00 00 00 displacements.
    (void)sz;

    // The stub has these jumps that need patching (displacement = 00 00 00 00):
    // 1. js .done      — after "test eax,eax" for handle check
    // 2. jnz .close    — quit check
    // 3. jnz .sleep    — paused check
    // 4. je .sleep     — rd==wr check
    // 5. jmp .loop     — after .adv
    // 6. jmp .loop     — after .sleep

    // Find key markers by scanning for specific byte patterns:
    // Pattern: 0F 88 00 00 00 00 = js rel32 (handle < 0 → done)
    // Pattern: 0F 85 00 00 00 00 = jnz rel32 (quit → close, paused → sleep)
    // Pattern: 0F 84 00 00 00 00 = je rel32 (rd==wr → sleep)
    // Pattern: E9 00 00 00 00    = jmp rel32 (→ loop)

    int js_done = -1;         // position of js displacement
    int jnz_close = -1;       // first jnz
    int jnz_sleep = -1;       // second jnz
    int je_sleep = -1;        // je
    int jmp_loop1 = -1;       // first jmp (after adv)
    int jmp_loop2 = -1;       // second jmp (after sleep)

    int jnz_count = 0, jmp_count = 0;

    for (int i = 0; i < (int)sz - 5; i++) {
        if (code[i] == 0x0f && code[i+1] == 0x88 &&
            code[i+2] == 0 && code[i+3] == 0 && code[i+4] == 0 && code[i+5] == 0) {
            js_done = i + 2;
            i += 5;
        } else if (code[i] == 0x0f && code[i+1] == 0x85 &&
                   code[i+2] == 0 && code[i+3] == 0 && code[i+4] == 0 && code[i+5] == 0) {
            if (jnz_count == 0) jnz_close = i + 2;
            else jnz_sleep = i + 2;
            jnz_count++;
            i += 5;
        } else if (code[i] == 0x0f && code[i+1] == 0x84 &&
                   code[i+2] == 0 && code[i+3] == 0 && code[i+4] == 0 && code[i+5] == 0) {
            je_sleep = i + 2;
            i += 5;
        } else if (code[i] == 0xe9 &&
                   code[i+1] == 0 && code[i+2] == 0 && code[i+3] == 0 && code[i+4] == 0) {
            if (jmp_count == 0) jmp_loop1 = i + 1;
            else jmp_loop2 = i + 1;
            jmp_count++;
            i += 4;
        }
    }

    // Identify label positions:
    // .done is the epilogue: scan backwards from end for 0x41 0x5f (pop r15)
    int lbl_done = -1;
    for (int i = (int)sz - 10; i > 0; i--) {
        if (code[i] == 0x41 && code[i+1] == 0x5f) { lbl_done = i; break; }
    }

    // .close is `mov edi, r14d; call [r12+24]` = 44 89 f7 41 ff 54 24 18
    int lbl_close = -1;
    for (int i = (int)sz - 15; i > 0; i--) {
        if (code[i] == 0x44 && code[i+1] == 0x89 && code[i+2] == 0xf7 &&
            code[i+3] == 0x41 && code[i+4] == 0xff && code[i+5] == 0x54 &&
            code[i+6] == 0x24 && code[i+7] == 0x18) {
            lbl_close = i; break;
        }
    }

    // .sleep is `mov edi, 500` = bf f4 01 00 00
    int lbl_sleep = -1;
    for (int i = 0; i < (int)sz - 5; i++) {
        if (code[i] == 0xbf && code[i+1] == 0xf4 && code[i+2] == 0x01 &&
            code[i+3] == 0x00 && code[i+4] == 0x00) {
            lbl_sleep = i; break;
        }
    }

    // .loop is the first `mov eax, [r13+8]` after set_volume = 41 8b 45 08
    // It's the start of the quit check.  Find it after the skip_vol add rsp.
    int lbl_loop = -1;
    // scan for 48 83 c4 40 (add rsp, 64) followed by 41 8b 45 08
    for (int i = 0; i < (int)sz - 8; i++) {
        if (code[i] == 0x48 && code[i+1] == 0x83 && code[i+2] == 0xc4 && code[i+3] == 0x40 &&
            code[i+4] == 0x41 && code[i+5] == 0x8b && code[i+6] == 0x45 && code[i+7] == 0x08) {
            lbl_loop = i + 4;
            break;
        }
    }

    // Helper to write a 32-bit LE displacement: target - (patch_pos + 4)
    #define PATCH(pos, target) do { \
        int32_t d = (int32_t)((target) - ((pos) + 4)); \
        code[(pos)+0] = (uint8_t)(d);       \
        code[(pos)+1] = (uint8_t)(d >> 8);  \
        code[(pos)+2] = (uint8_t)(d >> 16); \
        code[(pos)+3] = (uint8_t)(d >> 24); \
    } while(0)

    if (js_done >= 0 && lbl_done >= 0)   PATCH(js_done, lbl_done);
    if (jnz_close >= 0 && lbl_close >= 0) PATCH(jnz_close, lbl_close);
    if (jnz_sleep >= 0 && lbl_sleep >= 0) PATCH(jnz_sleep, lbl_sleep);
    if (je_sleep >= 0 && lbl_sleep >= 0)   PATCH(je_sleep, lbl_sleep);
    if (jmp_loop1 >= 0 && lbl_loop >= 0)   PATCH(jmp_loop1, lbl_loop);
    if (jmp_loop2 >= 0 && lbl_loop >= 0)   PATCH(jmp_loop2, lbl_loop);

    #undef PATCH
}

// ---------------------------------------------------------------------------
// Minimal ELF loader for injecting a PIE into the remote process.
// Ported from ps5-new-overlay (GPL-3, John Törnblom / kus).
// ---------------------------------------------------------------------------
#define ROUND_PG(x) (((x) + (PAGE_SZ - 1)) & ~(size_t)(PAGE_SZ - 1))
#define TRUNC_PG(x) ((x) & ~(size_t)(PAGE_SZ - 1))
#define PFLAGS(x) ((((x)&PF_R)?PROT_READ:0)|(((x)&PF_W)?PROT_WRITE:0)|(((x)&PF_X)?PROT_EXEC:0))

static intptr_t elfldr_load(pid_t pid, uint8_t *elf, intptr_t fn_mmap,
                            const uint32_t *extra_handles, int nextra) {
    Elf64_Ehdr *ehdr = (Elf64_Ehdr *)elf;
    if (ehdr->e_ident[0]!=0x7f||ehdr->e_ident[1]!='E'||ehdr->e_ident[2]!='L'||ehdr->e_ident[3]!='F') {
        L("elfldr: bad ELF magic"); return 0;
    }
    Elf64_Phdr *phdr = (Elf64_Phdr *)(elf + ehdr->e_phoff);
    Elf64_Shdr *shdr = (Elf64_Shdr *)(elf + ehdr->e_shoff);

    size_t min_va = (size_t)-1, max_va = 0;
    for (int i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD) continue;
        if (phdr[i].p_vaddr < min_va) min_va = phdr[i].p_vaddr;
        if (max_va < phdr[i].p_vaddr + phdr[i].p_memsz) max_va = phdr[i].p_vaddr + phdr[i].p_memsz;
    }
    min_va = TRUNC_PG(min_va);
    max_va = ROUND_PG(max_va);
    size_t base_size = max_va - min_va;

    /* mmap in target */
    long r = pt_call(pid, fn_mmap, 0, (uint64_t)base_size,
                     PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, (uint64_t)-1, 0);
    intptr_t base_addr = (intptr_t)r;
    if (base_addr <= 0 || base_addr == (intptr_t)MAP_FAILED) {
        L("elfldr: mmap(%zu) failed", base_size); return 0;
    }
    L("elfldr: base=%#lx size=%zu", (unsigned long)base_addr, base_size);

    /* build mirror locally */
    uint8_t *mirror = calloc(1, base_size);
    if (!mirror) return 0;

    /* copy PT_LOAD segments */
    for (int i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD || !phdr[i].p_filesz) continue;
        memcpy(mirror + phdr[i].p_vaddr, elf + phdr[i].p_offset, phdr[i].p_filesz);
    }

    /* apply relocations */
    int error = 0;
    for (int i = 0; i < ehdr->e_shnum && !error; i++) {
        if (shdr[i].sh_type != SHT_RELA) continue;
        Elf64_Shdr *symsh = &shdr[shdr[i].sh_link];
        Elf64_Sym  *syms  = (Elf64_Sym *)(elf + symsh->sh_offset);
        const char *strs  = (const char *)(elf + shdr[symsh->sh_link].sh_offset);
        Elf64_Rela *rela  = (Elf64_Rela *)(elf + shdr[i].sh_offset);
        int nrel = (int)(shdr[i].sh_size / sizeof(Elf64_Rela));
        for (int j = 0; j < nrel && !error; j++) {
            uint32_t type = (uint32_t)(rela[j].r_info & 0xffffffff);
            uint32_t sym  = (uint32_t)(rela[j].r_info >> 32);
            intptr_t *loc = (intptr_t *)(mirror + rela[j].r_offset);
            if (type == R_X86_64_RELATIVE) {
                *loc = base_addr + rela[j].r_addend;
            } else if (type == R_X86_64_GLOB_DAT || type == R_X86_64_JMP_SLOT || type == R_X86_64_64) {
                intptr_t val = 0;
                if (syms[sym].st_shndx != SHN_UNDEF) {
                    val = base_addr + syms[sym].st_value;
                } else {
                    const char *name = strs + syms[sym].st_name;
                    char nid[12];
                    nid_encode(name, nid);
                    val = kernel_dynlib_resolve(pid, 0x1, nid);
                    if (!val) val = kernel_dynlib_resolve(pid, 0x2001, nid);
                    for (int k = 0; k < nextra && !val; k++)
                        val = kernel_dynlib_resolve(pid, extra_handles[k], nid);
                    if (!val && (ELF64_ST_BIND(syms[sym].st_info) != STB_WEAK)) {
                        L("elfldr: unresolved symbol '%s'", name);
                        error = 1;
                    }
                }
                if (type == R_X86_64_64) *loc = val + rela[j].r_addend;
                else *loc = val;
            }
        }
    }

    /* copy to target */
    if (!error) {
        if (kernel_proc_copyin(pid, mirror, base_addr, base_size) != 0) {
            L("elfldr: copyin failed"); error = 1;
        }
    }

    /* set protection */
    if (!error) {
        for (int i = 0; i < ehdr->e_phnum; i++) {
            if (phdr[i].p_type != PT_LOAD || !phdr[i].p_memsz) continue;
            int prot = PFLAGS(phdr[i].p_flags);
            if (phdr[i].p_flags & PF_X)
                kernel_mprotect(pid, base_addr + phdr[i].p_vaddr, ROUND_PG(phdr[i].p_memsz), prot);
        }
    }

    free(mirror);
    if (error) return 0;
    L("elfldr: entry at %#lx", (unsigned long)(base_addr + ehdr->e_entry));
    return base_addr + ehdr->e_entry;
}

// ---------------------------------------------------------------------------
// Resolve a Mono symbol in target by NID from libmonosgen-2.0.sprx
// ---------------------------------------------------------------------------
static intptr_t resolve_mono(pid_t pid, uint32_t mono_handle, const char *name) {
    char nid[12];
    nid_encode(name, nid);
    return kernel_dynlib_resolve(pid, mono_handle, nid);
}

// ---------------------------------------------------------------------------
// Inject the overlay ELF and start its thread
// ---------------------------------------------------------------------------
static intptr_t inject_overlay(pid_t pid, uint8_t *elf_data, intptr_t fn_mmap,
                               intptr_t fn_pthread_create, intptr_t fn_usleep) {
    /* resolve library handles FIRST so the ELF loader can link against them */
    uint32_t mono_h = 0;
    if (kernel_dynlib_handle(pid, "libmonosgen-2.0.sprx", &mono_h) || !mono_h) {
        L("overlay: libmonosgen not found"); return 0;
    }
    L("overlay: mono handle %#x", mono_h);

    uint32_t libc_h = 0;
    kernel_dynlib_handle(pid, "libSceLibcInternal.sprx", &libc_h);
    L("overlay: libc handle %#x", libc_h);

    uint32_t extra_h[4];
    int nextra = 0;
    extra_h[nextra++] = mono_h;
    if (libc_h) extra_h[nextra++] = libc_h;

    intptr_t entry = elfldr_load(pid, elf_data, fn_mmap, extra_h, nextra);
    if (!entry) { L("overlay: ELF load failed"); return 0; }

    struct overlay_args oa;
    memset(&oa, 0, sizeof oa);
    oa.usleep_fn              = (uint64_t)fn_usleep;
    oa.pthread_create_fn      = (uint64_t)fn_pthread_create;

    /* resolve sceKernelMprotect for JIT page patching */
    uint32_t ksys_h = 0;
    if (kernel_dynlib_handle(pid, "libkernel_sys.sprx", &ksys_h) != 0 || !ksys_h)
        kernel_dynlib_handle(pid, "libkernel.sprx", &ksys_h);
    if (ksys_h) {
        char nid[12];
        oa.mprotect_fn = (uint64_t)kernel_dynlib_resolve(pid, ksys_h, nid_encode("sceKernelMprotect", nid));
        L("overlay: sceKernelMprotect = %#lx", (unsigned long)oa.mprotect_fn);
    }

    oa.mono_get_root_domain   = (uint64_t)resolve_mono(pid, mono_h, "mono_get_root_domain");
    oa.mono_thread_attach     = (uint64_t)resolve_mono(pid, mono_h, "mono_thread_attach");
    oa.mono_domain_assembly_open = (uint64_t)resolve_mono(pid, mono_h, "mono_domain_assembly_open");
    oa.mono_assembly_get_image= (uint64_t)resolve_mono(pid, mono_h, "mono_assembly_get_image");
    oa.mono_class_from_name   = (uint64_t)resolve_mono(pid, mono_h, "mono_class_from_name");
    oa.mono_class_get_method_from_name = (uint64_t)resolve_mono(pid, mono_h, "mono_class_get_method_from_name");
    oa.mono_class_get_property_from_name = (uint64_t)resolve_mono(pid, mono_h, "mono_class_get_property_from_name");
    oa.mono_property_get_get_method = (uint64_t)resolve_mono(pid, mono_h, "mono_property_get_get_method");
    oa.mono_property_get_set_method = (uint64_t)resolve_mono(pid, mono_h, "mono_property_get_set_method");
    oa.mono_compile_method    = (uint64_t)resolve_mono(pid, mono_h, "mono_compile_method");
    oa.mono_runtime_invoke    = (uint64_t)resolve_mono(pid, mono_h, "mono_runtime_invoke");
    oa.mono_runtime_object_init = (uint64_t)resolve_mono(pid, mono_h, "mono_runtime_object_init");
    oa.mono_object_new        = (uint64_t)resolve_mono(pid, mono_h, "mono_object_new");
    oa.mono_string_new        = (uint64_t)resolve_mono(pid, mono_h, "mono_string_new");

    if (!oa.mono_get_root_domain || !oa.mono_thread_attach || !oa.mono_class_from_name) {
        L("overlay: missing Mono symbols (root=%lx attach=%lx cfn=%lx)",
          (unsigned long)oa.mono_get_root_domain, (unsigned long)oa.mono_thread_attach,
          (unsigned long)oa.mono_class_from_name);
        return 0;
    }
    L("overlay: Mono symbols resolved");

    /* allocate overlay_args in target */
    long args_ret = pt_call(pid, fn_mmap, 0, (uint64_t)PAGE_SZ,
                            PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE,
                            (uint64_t)-1, 0);
    intptr_t args_addr = (intptr_t)args_ret;
    if (args_addr <= 0 || args_addr == (intptr_t)MAP_FAILED) {
        L("overlay: mmap args failed"); return 0;
    }
    /* Patch CheckRunningOnMainThread while ShellUI is ptrace-stopped.
       Uses args page as scratch for strings passed to Mono via pt_call. */
    {
        intptr_t str_addr = args_addr + 512;
        long dom = pt_call(pid, (intptr_t)oa.mono_get_root_domain, 0,0,0,0,0,0);
        if (dom) {
            const char core_dll[] = "Sce.PlayStation.Core.dll";
            kernel_proc_copyin(pid, core_dll, str_addr, sizeof core_dll);
            long asm_h = pt_call(pid, (intptr_t)oa.mono_domain_assembly_open,
                                 (uint64_t)dom, (uint64_t)str_addr, 0,0,0,0);
            if (asm_h) {
                long img = pt_call(pid, (intptr_t)oa.mono_assembly_get_image,
                                   (uint64_t)asm_h, 0,0,0,0,0);
                if (img) {
                    const char ns[] = "Sce.PlayStation.Core.Runtime";
                    const char cn[] = "Diagnostics";
                    kernel_proc_copyin(pid, ns, str_addr + 64, sizeof ns);
                    kernel_proc_copyin(pid, cn, str_addr + 128, sizeof cn);
                    long cls = pt_call(pid, (intptr_t)oa.mono_class_from_name,
                                       (uint64_t)img, (uint64_t)(str_addr+64),
                                       (uint64_t)(str_addr+128), 0,0,0);
                    if (cls) {
                        const char mn[] = "CheckRunningOnMainThread";
                        kernel_proc_copyin(pid, mn, str_addr + 192, sizeof mn);
                        long meth = pt_call(pid, (intptr_t)oa.mono_class_get_method_from_name,
                                            (uint64_t)cls, (uint64_t)(str_addr+192), 0, 0,0,0);
                        if (meth) {
                            long native = pt_call(pid, (intptr_t)oa.mono_compile_method,
                                                  (uint64_t)meth, 0,0,0,0,0);
                            if (native) {
                                uint8_t ret = 0xC3;
                                kernel_mprotect(pid, native & ~0xFFFLL, 0x1000, 7);
                                kernel_proc_copyin(pid, &ret, (intptr_t)native, 1);
                                kernel_mprotect(pid, native & ~0xFFFLL, 0x1000, 5);
                                L("overlay: patched CheckRunningOnMainThread at %#lx",
                                  (unsigned long)native);
                            }
                        }
                    }
                }
            }
        }
        if (!dom) L("overlay: main-thread patch skipped (no domain)");
    }

    kernel_proc_copyin(pid, &oa, args_addr, sizeof oa);

    /* create thread */
    intptr_t tid_addr = args_addr + (intptr_t)sizeof(oa);
    uint64_t tid_zero = 0;
    kernel_proc_copyin(pid, &tid_zero, tid_addr, 8);

    L("overlay: pthread_create(entry=%#lx, args=%#lx)", (unsigned long)entry, (unsigned long)args_addr);
    long cr = pt_call(pid, fn_pthread_create,
                      (uint64_t)tid_addr, 0, (uint64_t)entry, (uint64_t)args_addr, 0, 0);
    if (cr != 0) { L("overlay: pthread_create returned %ld", cr); return 0; }
    L("overlay: thread created in SceShellUI");

    return args_addr;
}

// ---------------------------------------------------------------------------
// copyin helper: try kernel_proc_copyin, fall back to ptrace PT_IO
// ---------------------------------------------------------------------------
static int copyin_fallback(pid_t pid, const void *buf, intptr_t addr, size_t len) {
    int rc = kernel_proc_copyin(pid, buf, addr, len);
    if (rc == 0) return 0;
    L("kernel_proc_copyin failed (%d), trying pt_copyin fallback", rc);
    rc = pt_copyin(pid, buf, addr, len);
    if (rc == 0) { L("pt_copyin fallback succeeded"); return 0; }
    L("pt_copyin fallback also failed (%d)", rc);
    return rc;
}

// ---------------------------------------------------------------------------
// sui_inject
// ---------------------------------------------------------------------------
int sui_inject(pid_t *shellui_pid_out, intptr_t *ring_addr_out,
               intptr_t *overlay_addr_out,
               void (*log)(const char *, ...)) {
    g_log = log;

    // 1. Find SceShellUI
    pid_t sui = find_shellui();
    if (sui <= 0) { L("SceShellUI not found"); return -1; }
    L("SceShellUI pid %d", (int)sui);

    // 2. Elevate for ptrace
    uint64_t saved_authid = kernel_get_ucred_authid(getpid());
    if (!saved_authid) { L("failed to get own authid"); return -2; }
    if (kernel_set_ucred_authid(getpid(), PTRACE_AUTHID) != 0) {
        L("failed to set ptrace authid");
        return -2;
    }
    L("elevated authid for ptrace");

    int result = -2;

    // 3. Attach
    if (pt_attach(sui) < 0) {
        L("pt_attach failed: %d", errno);
        goto restore_auth;
    }
    L("attached to SceShellUI");

    // 4. Resolve symbols
    {
        // syscall gadget: __error + 0xa
        intptr_t err_addr = resolve_any(sui, "__error");
        if (!err_addr) { L("can't resolve __error"); goto detach; }
        g_syscall_gadget = err_addr + 0xa;
        L("syscall gadget at %#lx", (unsigned long)g_syscall_gadget);

        intptr_t fn_pthread_create = resolve_any(sui, "pthread_create");
        if (!fn_pthread_create) { L("can't resolve pthread_create"); goto detach; }
        L("pthread_create at %#lx", (unsigned long)fn_pthread_create);

        // Audio symbols
        uint32_t ao_handle = 0;
        if (kernel_dynlib_handle(sui, "libSceAudioOut.sprx", &ao_handle) != 0 || !ao_handle) {
            L("libSceAudioOut not loaded in ShellUI"); goto detach;
        }

        char nid[12];
        intptr_t fn_ao_init = kernel_dynlib_resolve(sui, ao_handle, nid_encode("sceAudioOutInit", nid));
        intptr_t fn_ao_open = kernel_dynlib_resolve(sui, ao_handle, nid_encode("sceAudioOutOpen", nid));
        intptr_t fn_ao_output = kernel_dynlib_resolve(sui, ao_handle, nid_encode("sceAudioOutOutput", nid));
        intptr_t fn_ao_close = kernel_dynlib_resolve(sui, ao_handle, nid_encode("sceAudioOutClose", nid));
        intptr_t fn_ao_setvol = kernel_dynlib_resolve(sui, ao_handle, nid_encode("sceAudioOutSetVolume", nid));
        if (!fn_ao_open || !fn_ao_output || !fn_ao_close) {
            L("missing audio symbols: open=%lx output=%lx close=%lx",
              (unsigned long)fn_ao_open, (unsigned long)fn_ao_output, (unsigned long)fn_ao_close);
            goto detach;
        }
        L("audio: init=%lx open=%lx output=%lx close=%lx setvol=%lx",
          (unsigned long)fn_ao_init, (unsigned long)fn_ao_open,
          (unsigned long)fn_ao_output, (unsigned long)fn_ao_close,
          (unsigned long)fn_ao_setvol);

        // usleep (libkernel)
        intptr_t fn_usleep = resolve_any(sui, "usleep");
        if (!fn_usleep) { L("can't resolve usleep"); goto detach; }
        L("usleep at %#lx", (unsigned long)fn_usleep);

        // 5. Allocate memory via mmap inside ShellUI
        //    Bootstrap: write int3 on stack, make it executable, use as trap for pt_call,
        //    then pt_call(mmap) to get a proper anonymous mapping.
        struct reg check_regs;
        if (pt_getregs(sui, &check_regs)) { L("can't read regs for stack"); goto detach; }
        L("interrupted rsp=%#lx rip=%#lx", (unsigned long)check_regs.r_rsp, (unsigned long)check_regs.r_rip);

        size_t stub_sz = sizeof(STUB);
        size_t ctx_off = (stub_sz + 15) & ~(size_t)15;
        size_t ring_off = (ctx_off + sizeof(struct sui_stub_ctx) + 15) & ~(size_t)15;
        size_t total = ring_off + sizeof(struct sui_ring);
        total = (total + PAGE_SZ - 1) & ~(size_t)(PAGE_SZ - 1);

        // Write int3 on stack as bootstrap trap, make that page RWX
        uintptr_t boot_rsp = pt_entry_rsp((uintptr_t)check_regs.r_rsp);
        intptr_t boot_trap = (intptr_t)(boot_rsp - 64);
        uint8_t int3_byte = 0xCC;
        kernel_proc_copyin(sui, &int3_byte, boot_trap, 1);
        intptr_t boot_page = boot_trap & ~(intptr_t)(PAGE_SZ - 1);
        kernel_mprotect(sui, boot_page, PAGE_SZ, PROT_READ | PROT_WRITE | PROT_EXEC);
        g_trap_addr = boot_trap;
        L("bootstrap trap at %#lx", (unsigned long)boot_trap);

        // Resolve mmap wrapper in libkernel
        intptr_t fn_mmap = resolve_any(sui, "mmap");
        if (!fn_mmap) { L("can't resolve mmap"); goto detach; }
        L("mmap at %#lx", (unsigned long)fn_mmap);

        // pt_call(mmap, NULL, total, PROT_READ|PROT_WRITE, MAP_ANON|MAP_PRIVATE, -1, 0)
        long mmap_ret = pt_call(sui, fn_mmap,
                                0, (uint64_t)total,
                                PROT_READ | PROT_WRITE,
                                MAP_ANONYMOUS | MAP_PRIVATE,
                                (uint64_t)-1, 0);
        intptr_t mem = (intptr_t)mmap_ret;
        if (mem <= 0 || mem == (intptr_t)MAP_FAILED) {
            L("remote mmap(%zu) failed: %#lx", total, (unsigned long)mem);
            result = -3;
            goto detach;
        }
        L("mmap'd %zu bytes at %#lx in ShellUI", total, (unsigned long)mem);

        // 6. Prepare and copy stub code (memory is still RW from mmap)
        uint8_t stub_code[sizeof(STUB)];
        memcpy(stub_code, STUB, stub_sz);
        patch_stub(stub_code, stub_sz);

        if (copyin_fallback(sui, stub_code, mem, stub_sz) != 0) {
            L("copyin stub failed");
            result = -3;
            goto detach;
        }
        // The last byte of STUB is 0xCC (int3) — use as trap for pt_call
        g_trap_addr = mem + (intptr_t)stub_sz - 1;
        L("stub at %#lx, trap at %#lx", (unsigned long)mem, (unsigned long)g_trap_addr);

        // Readback check: verify first 4 bytes of stub landed correctly
        {
            uint8_t check[4] = {0};
            kernel_proc_copyout(sui, mem, check, sizeof check);
            if (memcmp(check, stub_code, sizeof check) != 0) {
                L("stub readback mismatch: got %02x%02x%02x%02x expected %02x%02x%02x%02x",
                  check[0], check[1], check[2], check[3],
                  stub_code[0], stub_code[1], stub_code[2], stub_code[3]);
            } else {
                L("stub readback OK");
            }
        }

        // 7. Prepare and copy context
        struct sui_stub_ctx ctx;
        ctx.ao_init       = fn_ao_init ? fn_ao_init : fn_usleep;
        ctx.ao_open       = fn_ao_open;
        ctx.ao_output     = fn_ao_output;
        ctx.ao_close      = fn_ao_close;
        ctx.ao_set_volume = fn_ao_setvol;
        ctx.usleep_fn     = fn_usleep;
        ctx.ring          = mem + (intptr_t)ring_off;

        if (copyin_fallback(sui, &ctx, mem + (intptr_t)ctx_off, sizeof ctx) != 0) {
            L("copyin ctx failed");
            result = -3;
            goto detach;
        }

        // 8. Zero the ring
        struct sui_ring ring_init;
        memset(&ring_init, 0, sizeof ring_init);
        ring_init.volume = 60;
        if (copyin_fallback(sui, &ring_init, mem + (intptr_t)ring_off, sizeof ring_init) != 0) {
            L("copyin ring failed");
            result = -3;
            goto detach;
        }

        // 9. Now make executable — after all copies are done
        int mprot_rc = kernel_mprotect(sui, mem, total, PROT_READ | PROT_WRITE | PROT_EXEC);
        L("mprotect RWX: %d", mprot_rc);
        if (mprot_rc != 0) {
            L("WARNING: mprotect to RWX failed (%d), stub may not execute", mprot_rc);
        }

        // 10. Create thread: pthread_create(&tid, NULL, stub, ctx_ptr)
        intptr_t tid_addr = mem + (intptr_t)ring_off + (intptr_t)sizeof(struct sui_ring);
        intptr_t stub_addr = mem;
        intptr_t ctx_addr = mem + (intptr_t)ctx_off;
        uint64_t tid_zero = 0;
        kernel_proc_copyin(sui, &tid_zero, tid_addr, 8);

        L("calling pthread_create(tid=%#lx, NULL, stub=%#lx, ctx=%#lx)",
          (unsigned long)tid_addr, (unsigned long)stub_addr, (unsigned long)ctx_addr);

        long cr = pt_call(sui, fn_pthread_create,
                          (uint64_t)tid_addr, 0, (uint64_t)stub_addr, (uint64_t)ctx_addr,
                          0, 0);
        if (cr != 0) {
            L("pthread_create returned %ld", cr);
            result = -4;
            goto detach;
        }
        L("audio thread created in SceShellUI");

        // 11. Inject overlay ELF (optional — non-fatal if it fails)
        intptr_t ov_addr = 0;
#if !defined(NO_OVERLAY)
        {
            extern unsigned char _overlay_elf[];
            extern unsigned int  _overlay_elf_len;
            if (_overlay_elf_len > 0) {
                ov_addr = inject_overlay(sui, _overlay_elf, fn_mmap,
                                         fn_pthread_create, fn_usleep);
                if (ov_addr)
                    L("overlay injected, args at %#lx", (unsigned long)ov_addr);
                else
                    L("overlay injection failed (non-fatal)");
            } else {
                L("no overlay ELF embedded, skipping");
            }
        }
#else
        L("overlay disabled (NO_OVERLAY)");
#endif

        // Success
        if (shellui_pid_out) *shellui_pid_out = sui;
        if (ring_addr_out) *ring_addr_out = mem + (intptr_t)ring_off;
        if (overlay_addr_out) *overlay_addr_out = ov_addr;
        result = (int)sui;
    }

detach:
    pt_detach(sui);
    L("detached from SceShellUI");

restore_auth:
    kernel_set_ucred_authid(getpid(), saved_authid);
    L("restored authid");

    return result;
}
