// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from bloodborne-runtime/src/runtime_thread.c (GPL-2.0-or-later).
// Guest entries run only through the supplied bbcpu callback.
#define _XOPEN_SOURCE 700
#include "bb_nid_eq.h"
#include "bb_switch_thread.h"
#include "bb_leave.h"

#include <errno.h>
#include <sched.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ERR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
#define ATTR_MAGIC UINT32_C(0x41545452)
#define GUEST_POINTER_LIMIT (UINT64_C(1) << 40)
enum { MIN_STACK = 64 * 1024, DEFAULT_STACK = 1024 * 1024,
       STACK_MARGIN = 256 * 1024, DEFAULT_PRIO = 700 };

typedef struct ThreadAttr {
    uint32_t magic;
    int detached, policy, prio, inherit;
    uint64_t stack, guard, affinity;
    void *stack_addr;
    struct ThreadAttr *next;
} ThreadAttr;

typedef struct GuestThread {
    uint64_t *tcb;
    uint8_t *tls_block;
    pthread_t host;
    uintptr_t entry, argument, result;
    void *(*native_entry)(void *); // a native start (bb_switch_thread_spawn_native)
    ThreadAttr attr;
    uint32_t signal_mask[4]; // FreeBSD/Orbis 128-bit sigset_t, owned by this guest thread.
    char name[32];
    int detached, finished, joined, host_owned;
    int left; // ended for the launcher (bb_leave_at_boundary)
    void *guest_stack;
    size_t guest_stack_size;
    /* Cooperative Boehm GC stop-the-world state (PS4 sig=30 exception handler). */
    void *cpu;
    uint32_t *cpu_gc_stop;
    uint8_t *gc_uctx;
    _Atomic int gc_state;
    jmp_buf exit_jump;
    struct GuestThread *next;
} GuestThread;

static BbSwitchThreadState *active;
static _Thread_local GuestThread *current;

// Leaving for the launcher (bb_leave.h).
atomic_int bb_leave_mode;
atomic_int bb_fast_gate;
static atomic_int leave_gate_held;
static _Thread_local int locks_held;      // the game's mutexes and rwlocks this thread holds
static _Thread_local int end_at_boundary; // a skipped wait: end at the boundary regardless
static atomic_int leave_requested;
static jmp_buf *main_leave_point;         // the game's main thread (host-owned): main.c's enter_guest
static pthread_t main_leave_host;
static atomic_int main_leave_set;
static atomic_int main_only;              // only the main thread ends for now
enum { MAX_WAKERS = 16 };
static void (*wakers[MAX_WAKERS])(void);
static atomic_int waker_count;
// crash_report.c: how deep this thread is in port calls (1 inside the outermost one).
unsigned bb_crash_port_depth(void) __attribute__((weak));

void bb_leave_set_mode(int mode)
{
    atomic_store(&bb_leave_mode, mode);
    if (mode != BB_LEAVE_NONE) {
        if (!atomic_exchange(&leave_gate_held, 1))
            atomic_fetch_add(&bb_fast_gate, 1);
    } else {
        if (atomic_exchange(&leave_gate_held, 0))
            atomic_fetch_sub(&bb_fast_gate, 1);
    }
}

/* ---- Cooperative Boehm GC Stop-The-World (PS4 sig=30) ---- */
enum {
    GC_TH_GUEST = 0,
    GC_TH_HOST = 1,
    GC_TH_HOST_SUSPENDED = 2,
};

extern void bbcpu_gc_snapshot_regs(const void *cpu, uint64_t out_r[16], uint64_t *out_rip) __attribute__((weak));
extern uint64_t bbcpu_gc_call_handler(uintptr_t fn, uint64_t arg0, uint64_t arg1,
                                      void *guest_stack, size_t stack_size) __attribute__((weak));
extern void bbcpu_gc_set_tcb(uintptr_t tcb) __attribute__((weak));

static _Atomic uintptr_t gc_exc_handler;
static _Atomic uint32_t gc_stw_self_count;
static _Atomic uint32_t gc_stw_proxy_count;
static _Atomic uint32_t gc_stw_esrch_count;
static pthread_mutex_t gc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc_resume_cond = PTHREAD_COND_INITIALIZER;
static int gc_waker_registered;
static _Thread_local int tls_in_gc_handler;

static void gc_fast_gate_inc(void) { atomic_fetch_add_explicit(&bb_fast_gate, 1, memory_order_acq_rel); }
static void gc_fast_gate_dec(void) { atomic_fetch_sub_explicit(&bb_fast_gate, 1, memory_order_acq_rel); }

static void gc_leave_wake(void)
{
    pthread_mutex_lock(&gc_lock);
    pthread_cond_broadcast(&gc_resume_cond);
    pthread_mutex_unlock(&gc_lock);
}

static void fill_orbis_ucontext(uint8_t *uctx, const void *cpu)
{
    uint64_t r[16] = {0};
    uint64_t rip = 0;
    if (cpu && bbcpu_gc_snapshot_regs) bbcpu_gc_snapshot_regs(cpu, r, &rip);
    memset(uctx, 0, 256);
    uint64_t *q = (uint64_t *)uctx;
    /* x86 encoding order in BbCpu: 0=RAX 1=RCX 2=RDX 3=RBX 4=RSP 5=RBP 6=RSI 7=RDI 8..15=R8..R15.
     * Orbis ucontext_t: uc_mcontext starts at +0x40; GC_suspend_handler copies [0x00..0xd8]
     * to gc_thread[0x20..0xf8], GC_push_all_stacks scans gc_thread[0x68..0xd8] (= uctx[0x48..0xb8]),
     * and PS4Util.prx +0x270 reads mc_rsp at uctx[0xf8]. */
    q[0x48 / 8] = r[7];  /* mc_rdi */
    q[0x50 / 8] = r[6];  /* mc_rsi */
    q[0x58 / 8] = r[2];  /* mc_rdx */
    q[0x60 / 8] = r[1];  /* mc_rcx */
    q[0x68 / 8] = r[8];  /* mc_r8  */
    q[0x70 / 8] = r[9];  /* mc_r9  */
    q[0x78 / 8] = r[0];  /* mc_rax */
    q[0x80 / 8] = r[3];  /* mc_rbx */
    q[0x88 / 8] = r[5];  /* mc_rbp */
    q[0x90 / 8] = r[10]; /* mc_r10 */
    q[0x98 / 8] = r[11]; /* mc_r11 */
    q[0xa0 / 8] = r[12]; /* mc_r12 */
    q[0xa8 / 8] = r[13]; /* mc_r13 */
    q[0xb0 / 8] = r[14]; /* mc_r14 */
    q[0xb8 / 8] = r[15]; /* mc_r15 */
    q[0xe0 / 8] = rip;   /* mc_rip */
    q[0xf8 / 8] = r[4];  /* mc_rsp */
}

enum { GC_PROXY_MAX = 32, GC_PROXY_GUEST_STACK = 65536, GC_PROXY_HOST_STACK = 256 * 1024 };
typedef struct {
    int created;
    int busy;
    pthread_t host;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    void *guest_stack;
    GuestThread *target;
    uintptr_t handler;
} GcProxy;
static GcProxy gc_proxies[GC_PROXY_MAX];
static pthread_mutex_t gc_proxy_pool_lock = PTHREAD_MUTEX_INITIALIZER;

static void *gc_proxy_main(void *arg)
{
    GcProxy *p = (GcProxy *)arg;
    for (;;) {
        pthread_mutex_lock(&p->lock);
        while (!p->target) pthread_cond_wait(&p->cond, &p->lock);
        GuestThread *t = p->target;
        uintptr_t handler = p->handler;
        pthread_mutex_unlock(&p->lock);

        if (handler && t && t->gc_uctx && bbcpu_gc_call_handler) {
            fill_orbis_ucontext(t->gc_uctx, t->cpu);
            tls_in_gc_handler = 1;
            current = t;
            if (bbcpu_gc_set_tcb) bbcpu_gc_set_tcb((uintptr_t)t->tcb);
            bbcpu_gc_call_handler(handler, 30u, (uint64_t)(uintptr_t)t->gc_uctx,
                                  p->guest_stack, GC_PROXY_GUEST_STACK);
            current = NULL;
            tls_in_gc_handler = 0;
        }

        pthread_mutex_lock(&gc_lock);
        __atomic_store_n(&t->gc_state, GC_TH_HOST, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&gc_resume_cond);
        pthread_mutex_unlock(&gc_lock);
        gc_fast_gate_dec();

        pthread_mutex_lock(&p->lock);
        p->target = NULL;
        p->handler = 0;
        pthread_mutex_unlock(&p->lock);

        pthread_mutex_lock(&gc_proxy_pool_lock);
        p->busy = 0;
        pthread_mutex_unlock(&gc_proxy_pool_lock);
    }
    return NULL;
}

static int gc_dispatch_proxy(GuestThread *t, uintptr_t handler)
{
    pthread_mutex_lock(&gc_proxy_pool_lock);
    GcProxy *slot = NULL;
    for (int i = 0; i < GC_PROXY_MAX; ++i) {
        if (gc_proxies[i].created && !gc_proxies[i].busy) {
            gc_proxies[i].busy = 1;
            slot = &gc_proxies[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < GC_PROXY_MAX; ++i) {
            if (!gc_proxies[i].created) {
                GcProxy *p = &gc_proxies[i];
                void *gstack = active->callbacks.alloc_guest(GC_PROXY_GUEST_STACK, active->callbacks.opaque);
                if (!gstack) break;
                pthread_mutex_init(&p->lock, NULL);
                pthread_cond_init(&p->cond, NULL);
                p->guest_stack = gstack;
                p->target = NULL;
                p->handler = 0;
                p->busy = 1;
                pthread_attr_t attr;
                pthread_attr_init(&attr);
                pthread_attr_setstacksize(&attr, GC_PROXY_HOST_STACK);
                if (pthread_create(&p->host, &attr, gc_proxy_main, p) == 0) {
                    pthread_detach(p->host);
                    p->created = 1;
                    slot = p;
                } else {
                    p->busy = 0;
                }
                pthread_attr_destroy(&attr);
                break;
            }
        }
    }
    pthread_mutex_unlock(&gc_proxy_pool_lock);
    if (!slot) return -1;

    pthread_mutex_lock(&slot->lock);
    slot->target = t;
    slot->handler = handler;
    pthread_cond_signal(&slot->cond);
    pthread_mutex_unlock(&slot->lock);
    return 0;
}

void bbcpu_gc_bind_cpu(void *cpu, uint32_t *gc_stop)
{
    if (tls_in_gc_handler) return;
    GuestThread *t = current;
    if (!t || !cpu || !gc_stop) return;
    t->cpu_gc_stop = gc_stop;
    __atomic_store_n(&t->cpu, cpu, __ATOMIC_RELEASE);
}

void bbcpu_gc_safepoint(void *cpu_ptr)
{
    if (tls_in_gc_handler) return;
    GuestThread *t = current;
    if (!t || !t->cpu_gc_stop) return;
    while (__atomic_load_n(t->cpu_gc_stop, __ATOMIC_ACQUIRE) != 0u) {
        uint32_t prev = __atomic_load_n(t->cpu_gc_stop, __ATOMIC_ACQUIRE);
        if (!prev) break;
        if (!__atomic_compare_exchange_n(t->cpu_gc_stop, &prev, prev - 1u, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        uintptr_t handler = __atomic_load_n(&gc_exc_handler, __ATOMIC_ACQUIRE);
        if (handler && t->gc_uctx && bbcpu_gc_call_handler) {
            fill_orbis_ucontext(t->gc_uctx, cpu_ptr ? cpu_ptr : t->cpu);
            tls_in_gc_handler = 1;
            bbcpu_gc_call_handler(handler, 30u, (uint64_t)(uintptr_t)t->gc_uctx, NULL, 0);
            tls_in_gc_handler = 0;
        }
        gc_fast_gate_dec();
    }
}

void bb_gc_enter_host(void)
{
    if (tls_in_gc_handler) return;
    GuestThread *t = current;
    if (!t || !t->cpu_gc_stop) return;
    __atomic_store_n(&t->gc_state, GC_TH_HOST, __ATOMIC_SEQ_CST);
    if (__builtin_expect(__atomic_load_n(t->cpu_gc_stop, __ATOMIC_SEQ_CST) != 0u, 0)) {
        int expected = GC_TH_HOST;
        if (__atomic_compare_exchange_n(&t->gc_state, &expected, GC_TH_GUEST, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            bbcpu_gc_safepoint(t->cpu);
            __atomic_store_n(&t->gc_state, GC_TH_HOST, __ATOMIC_SEQ_CST);
        }
    }
}

void bb_gc_leave_host(void)
{
    if (tls_in_gc_handler) return;
    GuestThread *t = current;
    if (!t || !t->cpu_gc_stop) return;
    for (;;) {
        int expected = GC_TH_HOST;
        if (__builtin_expect(__atomic_compare_exchange_n(&t->gc_state, &expected, GC_TH_GUEST, 0,
                                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE), 1))
            break;
        if (expected != GC_TH_HOST_SUSPENDED) break;
        pthread_mutex_lock(&gc_lock);
        while (__atomic_load_n(&t->gc_state, __ATOMIC_ACQUIRE) == GC_TH_HOST_SUSPENDED && !bb_leaving()) {
            pthread_cond_wait(&gc_resume_cond, &gc_lock);
        }
        pthread_mutex_unlock(&gc_lock);
        if (bb_leaving()) {
            __atomic_store_n(&t->gc_state, GC_TH_GUEST, __ATOMIC_RELEASE);
            break;
        }
    }
    if (__builtin_expect(__atomic_load_n(t->cpu_gc_stop, __ATOMIC_ACQUIRE) != 0u, 0)) {
        bbcpu_gc_safepoint(t->cpu);
    }
}

void bbcpu_gc_nested_enter(void)
{
    if (tls_in_gc_handler) return;
    GuestThread *t = current;
    if (!t || !t->cpu_gc_stop) return;
    if (__atomic_load_n(&t->gc_state, __ATOMIC_ACQUIRE) != GC_TH_GUEST)
        bb_gc_leave_host();
}

void bbcpu_gc_nested_leave(void)
{
    if (tls_in_gc_handler) return;
    GuestThread *t = current;
    if (!t || !t->cpu_gc_stop) return;
    if (bb_crash_port_depth && bb_crash_port_depth() > 0)
        bb_gc_enter_host();
}

int bb_gc_install_exception_handler(int signum, uintptr_t handler)
{
    fprintf(stderr, "GC_EXC: InstallExceptionHandler(sig=%d, handler=%#llx)\n",
            signum, (unsigned long long)handler);
    if (signum == 30) {
        __atomic_store_n(&gc_exc_handler, handler, __ATOMIC_RELEASE);
        if (!gc_waker_registered) {
            gc_waker_registered = 1;
            bb_leave_add_waker(gc_leave_wake);
        }
    }
    return 0;
}

static GuestThread *find_thread(const void *handle);

int bb_gc_raise_exception(uintptr_t thread_handle, int signum)
{
    if (signum != 30) return ERR(ESRCH);
    uintptr_t handler = __atomic_load_n(&gc_exc_handler, __ATOMIC_ACQUIRE);
    if (!handler || bb_leaving()) return ERR(ESRCH);
    GuestThread *t = find_thread((const void *)thread_handle);
    if (!t || t == current || t->finished || t->left || t->native_entry ||
        !__atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE) || !t->cpu_gc_stop || !t->gc_uctx) {
        uint32_t e = __atomic_add_fetch(&gc_stw_esrch_count, 1, __ATOMIC_RELAXED);
        if (e <= 10 || (e % 100) == 0) {
            fprintf(stderr, "GC_EXC: RaiseException skip #%u (thread=%#llx, sig=%d) -> ESRCH\n",
                    e, (unsigned long long)thread_handle, signum);
        }
        return ERR(ESRCH);
    }

    /* If a proxy from the previous GC cycle is finishing its unwind, wait briefly for it. */
    if (__atomic_load_n(&t->gc_state, __ATOMIC_ACQUIRE) == GC_TH_HOST_SUSPENDED) {
        pthread_mutex_lock(&gc_lock);
        while (__atomic_load_n(&t->gc_state, __ATOMIC_ACQUIRE) == GC_TH_HOST_SUSPENDED && !bb_leaving()) {
            pthread_cond_wait(&gc_resume_cond, &gc_lock);
        }
        pthread_mutex_unlock(&gc_lock);
        if (bb_leaving() || t->finished || t->left) return ERR(ESRCH);
    }

    /* Dekker protocol with bb_gc_enter_host():
     * 1. Increment gc_stop (SEQ_CST) and fast_gate so T stops at any guest safepoint or host entry.
     * 2. Try to claim T if it is already parked in GC_TH_HOST. */
    gc_fast_gate_inc();
    __atomic_fetch_add(t->cpu_gc_stop, 1u, __ATOMIC_SEQ_CST);

    int expected = GC_TH_HOST;
    if (__atomic_compare_exchange_n(&t->gc_state, &expected, GC_TH_HOST_SUSPENDED, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        /* Claimed T while parked in host! Proxy will handle this suspend, so undo cpu_gc_stop. */
        __atomic_fetch_sub(t->cpu_gc_stop, 1u, __ATOMIC_RELEASE);
        if (gc_dispatch_proxy(t, handler) != 0) {
            pthread_mutex_lock(&gc_lock);
            __atomic_store_n(&t->gc_state, GC_TH_HOST, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&gc_resume_cond);
            pthread_mutex_unlock(&gc_lock);
            gc_fast_gate_dec();
            return ERR(ESRCH);
        }
        uint32_t pc = __atomic_add_fetch(&gc_stw_proxy_count, 1, __ATOMIC_RELAXED);
        if (pc <= 5 || (pc % 100) == 0) {
            fprintf(stderr, "GC_EXC: STW proxy #%u (thread=%s, self=%u)\n",
                    pc, t->name, __atomic_load_n(&gc_stw_self_count, __ATOMIC_RELAXED));
        }
        return 0;
    }

    /* T is in GC_TH_GUEST (or will see gc_stop != 0 in bb_gc_enter_host) and will run handler itself. */
    uint32_t sc = __atomic_add_fetch(&gc_stw_self_count, 1, __ATOMIC_RELAXED);
    if (sc <= 5 || (sc % 100) == 0) {
        fprintf(stderr, "GC_EXC: STW self #%u (thread=%s, proxy=%u)\n",
                sc, t->name, __atomic_load_n(&gc_stw_proxy_count, __ATOMIC_RELAXED));
    }
    return 0;
}

static void guest_write(void *address, size_t bytes)
{
    if (active->callbacks.written)
        active->callbacks.written((uintptr_t)address, bytes,
                                  active->callbacks.opaque);
}

static void note(const char *format, const char *name)
{
    if (!active->callbacks.log) return;
    char message[128];
    snprintf(message, sizeof(message), format, name);
    active->callbacks.log(message, active->callbacks.opaque);
}

static ThreadAttr default_attr(void)
{
    return (ThreadAttr){.magic = ATTR_MAGIC, .policy = 1,
                        .prio = DEFAULT_PRIO, .inherit = 4,
                        .stack = DEFAULT_STACK, .guard = 4096,
                        .affinity = 0x7f};
}

static size_t tls_offset(void)
{
    const uint64_t align = active->main_tls_align;
    return (size_t)((active->main_tls_memsz + align - 1) & ~(align - 1));
}

static int prepare_tls(GuestThread *thread)
{
    const size_t offset = tls_offset();
    uint8_t *block = active->callbacks.alloc_guest(offset + 512,
                                                    active->callbacks.opaque);
    if (!block || ((uintptr_t)block & (active->main_tls_align - 1)))
        return -1;
    memset(block, 0, offset + 512);
    if (active->main_tls_filesz)
        memcpy(block, active->main_tls_template,
               (size_t)active->main_tls_filesz);
    uint64_t *tcb = (uint64_t *)(block + offset);
    uint64_t *dtv = tcb + 8;
    tcb[0] = (uintptr_t)tcb;
    tcb[1] = (uintptr_t)dtv;
    tcb[2] = (uintptr_t)thread;
    thread->tls_block = block;
    thread->tcb = tcb;
    thread->gc_uctx = (uint8_t *)(tcb + 32);
    return 0;
}

// The renderer's host sampler (dev/gpu-profile) samples the game's main and render threads by
// name (renderer/shim/switch_thread_id.c). Weak: absent in host tests.
void bb_switch_sampler_register(const char *name) __attribute__((weak));
void bb_switch_thread_sched(const char *name, int prio, uint64_t affinity, int initial)
    __attribute__((weak));
void bb_switch_sched_forget(void) __attribute__((weak));

static void bind_current(GuestThread *thread)
{
    current = thread;
    active->callbacks.set_pointer((uintptr_t)thread->tcb,
                                  active->callbacks.opaque);
    char name[sizeof(thread->name)];
    pthread_mutex_lock(&active->lock);
    memcpy(name, thread->name, sizeof(name));
    pthread_mutex_unlock(&active->lock);
    active->callbacks.set_label(name, active->callbacks.opaque);
    if (bb_switch_sampler_register) bb_switch_sampler_register(name);
}

static GuestThread *new_thread(const char *name)
{
    GuestThread *thread = calloc(1, sizeof(*thread));
    if (!thread) return NULL;
#ifdef __SWITCH__
    if ((uintptr_t)thread >= GUEST_POINTER_LIMIT) {
        free(thread);
        return NULL;
    }
#endif
    thread->attr = default_attr();
    snprintf(thread->name, sizeof(thread->name), "%s", name ? name : "guest");
    if (prepare_tls(thread)) {
        free(thread);
        return NULL;
    }
    return thread;
}

static void publish(GuestThread *thread)
{
    pthread_mutex_lock(&active->lock);
    thread->next = active->threads;
    active->threads = thread;
    pthread_mutex_unlock(&active->lock);
}

static void unpublish(GuestThread *thread)
{
    pthread_mutex_lock(&active->lock);
    GuestThread **link = (GuestThread **)&active->threads;
    while (*link && *link != thread) link = &(*link)->next;
    if (*link) *link = thread->next;
    pthread_mutex_unlock(&active->lock);
}

static GuestThread *find_thread(const void *handle)
{
    GuestThread *result = NULL;
    pthread_mutex_lock(&active->lock);
    for (GuestThread *thread = active->threads; thread; thread = thread->next) {
        if (thread == handle) { result = thread; break; }
    }
    pthread_mutex_unlock(&active->lock);
    return result;
}

// Returns with the state mutex held when found; every attribute read/write
// must finish before unlocking because destroy can invalidate the handle.
static ThreadAttr *acquire_attr(ThreadAttr **slot)
{
    if (!slot) return NULL;
    pthread_mutex_lock(&active->lock);
    if (!*slot) {
        pthread_mutex_unlock(&active->lock);
        return NULL;
    }
    for (ThreadAttr *attr = active->attributes; attr; attr = attr->next) {
        if (attr == *slot && attr->magic == ATTR_MAGIC) {
            return attr;
        }
    }
    pthread_mutex_unlock(&active->lock);
    return NULL;
}

int bb_switch_thread_init(BbSwitchThreadState *state,
                          const BbSwitchThreadCallbacks *callbacks,
                          const void *main_tls_template, uint64_t filesz,
                          uint64_t memsz, uint64_t align)
{
    if (!state || !callbacks || active || !callbacks->alloc_guest ||
        !callbacks->enter_guest || !callbacks->set_pointer ||
        !callbacks->set_label || (filesz && !main_tls_template) ||
        filesz > memsz || memsz > (1u << 20))
        return -1;
    if (!align) align = 16;
    if (align > 4096 || (align & (align - 1))) return -1;
    memset(state, 0, sizeof(*state));
    state->callbacks = *callbacks;
    state->main_tls_template = main_tls_template;
    state->main_tls_filesz = filesz;
    state->main_tls_memsz = memsz;
    state->main_tls_align = align;
    if (pthread_mutex_init(&state->lock, NULL)) return -1;
    active = state;
    return 0;
}

int bb_switch_thread_attach_main(BbSwitchThreadState *state)
{
    if (state != active || current) return -1;
    GuestThread *thread = new_thread("main");
    if (!thread) return -1;
    thread->host = pthread_self();
    thread->host_owned = 1;
    publish(thread);
    bind_current(thread);
    if (bb_switch_thread_sched) bb_switch_thread_sched("main", thread->attr.prio, thread->attr.affinity, 1);
    return 0;
}

static GuestThread *current_thread(void)
{
    if (current) return current;
    GuestThread *thread = new_thread("host");
    if (!thread) return NULL;
    thread->host = pthread_self();
    thread->host_owned = 1;
    publish(thread);
    bind_current(thread);
    return thread;
}

static void *thread_self(void) { return current_thread(); }
int32_t *bb_switch_thread_errno_slot(void)
{
    GuestThread *thread = current_thread();
    return thread ? (int32_t *)(thread->tcb + 16) : NULL;
}

static int signal_buffer_valid(const void *address)
{
    uintptr_t start = (uintptr_t)address;
    size_t bytes = sizeof(current->signal_mask);
    return start >= active->guest_base && bytes <= active->guest_size &&
           start - active->guest_base <= active->guest_size - bytes;
}

static int32_t guest_sigprocmask(int32_t how, const void *set, void *oldset)
{
    GuestThread *thread = current_thread();
    if (!thread) return -1;
    int32_t error = 0;
    if ((set && !signal_buffer_valid(set)) || (oldset && !signal_buffer_valid(oldset))) error = 14;
    else if (set && (how < 1 || how > 3)) error = 22;
    if (error) {
        int32_t *slot = bb_switch_thread_errno_slot();
        *slot = error;
        guest_write(slot, sizeof(*slot));
        return -1;
    }
    uint32_t input[4];
    if (set) memcpy(input, set, sizeof(input)); // Input and output may alias.
    if (oldset) {
        memcpy(oldset, thread->signal_mask, sizeof(thread->signal_mask));
        guest_write(oldset, sizeof(thread->signal_mask));
    }
    if (set) {
        for (size_t i = 0; i < 4; ++i) {
            if (how == 1) thread->signal_mask[i] |= input[i];
            else if (how == 2) thread->signal_mask[i] &= ~input[i];
            else thread->signal_mask[i] = input[i];
        }
        // FreeBSD SIGKILL (9) and SIGSTOP (17) cannot be masked.
        thread->signal_mask[0] &= ~((UINT32_C(1) << 8) | (UINT32_C(1) << 16));
    }
    return 0;
}

static int32_t attr_init(ThreadAttr **out)
{
    if (!out) return ERR(EINVAL);
    ThreadAttr *attr = calloc(1, sizeof(*attr));
    if (!attr) return ERR(ENOMEM);
#ifdef __SWITCH__
    if ((uintptr_t)attr >= GUEST_POINTER_LIMIT) { free(attr); return ERR(ENOMEM); }
#endif
    *attr = default_attr();
    pthread_mutex_lock(&active->lock);
    attr->next = active->attributes;
    active->attributes = attr;
    pthread_mutex_unlock(&active->lock);
    *out = attr;
    guest_write(out, sizeof(*out));
    return 0;
}

static int32_t attr_destroy(ThreadAttr **slot)
{
    ThreadAttr *attr = acquire_attr(slot);
    if (!attr) return ERR(EINVAL);
    ThreadAttr **link = (ThreadAttr **)&active->attributes;
    while (*link && *link != attr) link = &(*link)->next;
    if (!*link) {
        pthread_mutex_unlock(&active->lock);
        return ERR(EINVAL);
    }
    *link = attr->next;
    attr->magic = 0;
    // Keep the tombstone allocated: a racing guest handle cannot become a
    // use-after-free. Attribute objects are small and live until process exit.
    *slot = NULL;
    pthread_mutex_unlock(&active->lock);
    guest_write(slot, sizeof(*slot));
    return 0;
}

static int32_t attr_get(void *handle, ThreadAttr **out)
{
    GuestThread *thread = find_thread(handle);
    if (!handle || !out) return ERR(EINVAL);
    if (!thread) return ERR(ESRCH);
    ThreadAttr *attr = acquire_attr(out);
    if (!attr) return ERR(EINVAL);
    ThreadAttr *next = attr->next;
    *attr = thread->attr;
    attr->magic = ATTR_MAGIC;
    attr->next = next;
    attr->detached = thread->detached;
    attr->stack_addr = thread->guest_stack;
    if (thread->guest_stack_size) attr->stack = thread->guest_stack_size;
    pthread_mutex_unlock(&active->lock);
    guest_write(attr, sizeof(*attr));
    return 0;
}

void bb_switch_thread_set_main_stack(void *stack, size_t size)
{
    if (!current) return;
    current->guest_stack = stack;
    current->guest_stack_size = size;
    current->attr.stack_addr = stack;
    current->attr.stack = size;
}

static int32_t attr_get_stackaddr(ThreadAttr **slot, void **out)
{
    if (!out) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    *out = a->stack_addr;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}

static int32_t attr_set_stackaddr(ThreadAttr **slot, void *addr)
{
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->stack_addr = addr;
    pthread_mutex_unlock(&active->lock);
    return 0;
}

static int32_t attr_get_stack_full(ThreadAttr **slot, void **addr_out, uint64_t *size_out)
{
    if (!addr_out || !size_out) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    *addr_out = a->stack_addr;
    *size_out = a->stack;
    pthread_mutex_unlock(&active->lock);
    guest_write(addr_out, sizeof(*addr_out));
    guest_write(size_out, sizeof(*size_out));
    return 0;
}

static int32_t attr_set_stack_full(ThreadAttr **slot, void *addr, uint64_t size)
{
    if (size < 16384 || size > (64u << 20)) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->stack_addr = addr;
    a->stack = size;
    pthread_mutex_unlock(&active->lock);
    return 0;
}

static int32_t attr_set_stack(ThreadAttr **slot, uint64_t size)
{
    if (size < 16384 || size > (64u << 20)) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->stack = size;
    pthread_mutex_unlock(&active->lock);
    return 0;
}
static int32_t attr_get_stack(ThreadAttr **slot, uint64_t *out)
{
    if (!out) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    *out = a->stack;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}
static int32_t attr_set_detach(ThreadAttr **slot, int value)
{
    if (value != 0 && value != 1) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->detached = value;
    pthread_mutex_unlock(&active->lock);
    return 0;
}
static int32_t attr_get_detach(ThreadAttr **slot, int *out)
{
    if (!out) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    *out = a->detached;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}
static int32_t attr_set_policy(ThreadAttr **slot, int value)
{
    if (value < 1 || value > 3) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->policy = value;
    pthread_mutex_unlock(&active->lock);
    return 0;
}
static int32_t attr_set_inherit(ThreadAttr **slot, int value)
{
    if (value != 0 && value != 4) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->inherit = value;
    pthread_mutex_unlock(&active->lock);
    return 0;
}
static int32_t attr_set_param(ThreadAttr **slot, const int *value)
{
    if (!value) return ERR(EINVAL);
    const int priority = *value;
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->prio = priority;
    pthread_mutex_unlock(&active->lock);
    return 0;
}
static int32_t attr_get_param(ThreadAttr **slot, int *out)
{
    if (!out) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    *out = a->prio;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}
static int32_t attr_set_affinity(ThreadAttr **slot, uint64_t value)
{
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->affinity = value;
    pthread_mutex_unlock(&active->lock);
    return 0;
}
static int32_t attr_get_affinity(ThreadAttr **slot, uint64_t *out)
{
    if (!out) return ERR(EINVAL);
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    *out = a->affinity;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}
static int32_t attr_set_guard(ThreadAttr **slot, uint64_t value)
{
    ThreadAttr *a = acquire_attr(slot);
    if (!a) return ERR(EINVAL);
    a->guard = value;
    pthread_mutex_unlock(&active->lock);
    return 0;
}

/* The guest's priority and core mask for a thread, given to the platform (bb_switch_sched.c).
 * `initial`: at the thread's start; otherwise a change it made itself. */
void bb_switch_thread_sched(const char *name, int prio, uint64_t affinity, int initial)
    __attribute__((weak));

static void *host_start(void *argument)
{
    GuestThread *thread = argument;
    bind_current(thread);
    if (bb_switch_thread_sched) {
        pthread_mutex_lock(&active->lock);
        char name[sizeof(thread->name)];
        memcpy(name, thread->name, sizeof(name));
        const int prio = thread->attr.prio;
        const uint64_t affinity = thread->attr.affinity;
        pthread_mutex_unlock(&active->lock);
        bb_switch_thread_sched(name, prio, affinity, 1);
    }
    if (setjmp(thread->exit_jump) == 0)
        thread->result = thread->native_entry
            ? (uintptr_t)thread->native_entry((void *)thread->argument)
            : active->callbacks.enter_guest(
                  thread->entry, thread->argument, thread->guest_stack,
                  thread->guest_stack_size, active->callbacks.opaque);
    /* Drain any pending GC suspend or active proxy before marking finished so GC_stop_world never hangs. */
    if (!bb_leaving()) {
        if (__atomic_load_n(&thread->gc_state, __ATOMIC_ACQUIRE) == GC_TH_HOST_SUSPENDED) {
            pthread_mutex_lock(&gc_lock);
            while (__atomic_load_n(&thread->gc_state, __ATOMIC_ACQUIRE) == GC_TH_HOST_SUSPENDED && !bb_leaving()) {
                pthread_cond_wait(&gc_resume_cond, &gc_lock);
            }
            pthread_mutex_unlock(&gc_lock);
        }
        if (thread->cpu && thread->cpu_gc_stop &&
            __atomic_load_n(thread->cpu_gc_stop, __ATOMIC_ACQUIRE) != 0u) {
            bbcpu_gc_safepoint(thread->cpu);
        }
    }
    if (bb_switch_sched_forget) bb_switch_sched_forget();
    pthread_mutex_lock(&active->lock);
    thread->finished = 1;
    ++active->exited;
    char name[sizeof(thread->name)];
    memcpy(name, thread->name, sizeof(name));
    pthread_mutex_unlock(&active->lock);
    note("guest thread exited: %s", name);
    return (void *)thread->result;
}

static int32_t create_thread(GuestThread **out, ThreadAttr **attr_slot, uintptr_t entry,
                             void *(*native_entry)(void *), void *argument, const char *name)
{
    if (!out || !entry) return ERR(EINVAL);
    ThreadAttr requested = default_attr();
    if (attr_slot) {
        ThreadAttr *attr = acquire_attr(attr_slot);
        if (!attr) return ERR(EINVAL);
        requested = *attr;
        requested.next = NULL;
        pthread_mutex_unlock(&active->lock);
    }
    GuestThread *thread = new_thread(name);
    if (!thread) return ERR(ENOMEM);
    if (current) memcpy(thread->signal_mask, current->signal_mask, sizeof(thread->signal_mask));
    thread->attr = requested;
    thread->entry = entry;
    thread->native_entry = native_entry;
    thread->argument = (uintptr_t)argument;
    thread->detached = thread->attr.detached;
    uint64_t size = thread->attr.stack < MIN_STACK ? MIN_STACK : thread->attr.stack;
    if (size > SIZE_MAX - STACK_MARGIN - 16383) {
        free(thread);
        return ERR(ENOMEM);
    }
    const size_t stack_bytes = ((size_t)size + STACK_MARGIN + 16383) &
                               ~(size_t)16383;
    thread->guest_stack = active->callbacks.alloc_guest(
        stack_bytes, active->callbacks.opaque);
    if (!thread->guest_stack) { free(thread); return ERR(ENOMEM); }
    thread->guest_stack_size = stack_bytes;
    pthread_attr_t host_attr;
    int error = pthread_attr_init(&host_attr);
    if (error) {
        free(thread);
        return ERR(error);
    }
    // 2 MiB host stacks: recompiled game functions are native calls with large frames (gcc's are
    // larger than clang's). More takes memory from the heap the GPU driver grows into.
    error = pthread_attr_setstacksize(&host_attr, 2u << 20);
    if (error) {
        pthread_attr_destroy(&host_attr);
        free(thread);
        return ERR(error);
    }
    publish(thread);
    error = pthread_create(&thread->host, &host_attr, host_start, thread);
    pthread_attr_destroy(&host_attr);
    if (error) {
        unpublish(thread);
        free(thread);
        return ERR(error);
    }
    if (thread->detached) pthread_detach(thread->host);
    pthread_mutex_lock(&active->lock);
    ++active->created;
    pthread_mutex_unlock(&active->lock);
    *out = thread;
    guest_write(out, sizeof(*out));
    char created_name[sizeof(thread->name)];
    pthread_mutex_lock(&active->lock);
    memcpy(created_name, thread->name, sizeof(created_name));
    pthread_mutex_unlock(&active->lock);
    // The guest start function and argument (raw; "Mapped image at" gives the eboot base).
    char created_line[sizeof(created_name) + 64];
    snprintf(created_line, sizeof(created_line), "%s entry %#lx argument %#lx", created_name,
             (unsigned long)entry, (unsigned long)(uintptr_t)argument);
    note("guest thread created: %s", created_line);
    return 0;
}

static int32_t create(GuestThread **out, ThreadAttr **attr_slot,
                      uintptr_t entry, void *argument, const char *name)
{ return create_thread(out, attr_slot, entry, NULL, argument, name); }

static int32_t thread_create(GuestThread **out, ThreadAttr **attr,
                             uintptr_t entry, void *argument,
                             const char *name)
{ return create(out, attr, entry, argument, name); }

static int32_t thread_join(GuestThread *thread, void **result)
{
    GuestThread *found = find_thread(thread);
    if (!found || found->host_owned) return ERR(ESRCH);
    if (found == current) return ERR(EAGAIN);
    pthread_mutex_lock(&active->lock);
    if (found->detached || found->joined) {
        pthread_mutex_unlock(&active->lock);
        return ERR(EINVAL);
    }
    found->joined = 1;
    pthread_mutex_unlock(&active->lock);
    void *value = NULL;
    int error = pthread_join(found->host, &value);
    if (error) return ERR(error);
    if (result) {
        *result = (void *)found->result;
        guest_write(result, sizeof(*result));
    }
    pthread_mutex_lock(&active->lock);
    ++active->joined;
    pthread_mutex_unlock(&active->lock);
    return 0;
}

static int32_t thread_detach(GuestThread *thread)
{
    GuestThread *found = find_thread(thread);
    if (!found) return ERR(ESRCH);
    pthread_mutex_lock(&active->lock);
    if (found->detached || found->joined) {
        pthread_mutex_unlock(&active->lock);
        return ERR(EINVAL);
    }
    found->detached = 1;
    pthread_mutex_unlock(&active->lock);
    if (!found->host_owned) {
        int error = pthread_detach(found->host);
        if (error) return ERR(error);
    }
    return 0;
}

static __attribute__((noreturn)) void thread_exit(void *value)
{
    GuestThread *thread = current_thread();
    if (!thread || thread->host_owned) {
        note("invalid guest thread exit: %s", "main/host");
        exit(21);
    }
    thread->result = (uintptr_t)value;
    longjmp(thread->exit_jump, 1);
}

static int32_t thread_yield(void) { return sched_yield() ? ERR(errno) : 0; }
static int32_t thread_get_prio(GuestThread *t, int *out)
{
    GuestThread *f = find_thread(t);
    if (!f) return ERR(ESRCH);
    if (!out) return ERR(EINVAL);
    pthread_mutex_lock(&active->lock);
    *out = f->attr.prio;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}
/* A change the thread makes to itself goes to the platform too (bb_switch_thread_sched). */
static void sched_changed(GuestThread *f)
{
    if (!bb_switch_thread_sched || f != current) return;
    pthread_mutex_lock(&active->lock);
    char name[sizeof(f->name)];
    memcpy(name, f->name, sizeof(name));
    const int prio = f->attr.prio;
    const uint64_t affinity = f->attr.affinity;
    pthread_mutex_unlock(&active->lock);
    bb_switch_thread_sched(name, prio, affinity, 0);
}
static int32_t thread_set_prio(GuestThread *t, int value)
{
    GuestThread *f = find_thread(t);
    if (!f) return ERR(ESRCH);
    pthread_mutex_lock(&active->lock);
    f->attr.prio = value;
    pthread_mutex_unlock(&active->lock);
    sched_changed(f);
    return 0;
}
static int32_t thread_set_affinity(GuestThread *t, uint64_t value)
{
    GuestThread *f = find_thread(t);
    if (!f) return ERR(ESRCH);
    pthread_mutex_lock(&active->lock);
    f->attr.affinity = value;
    pthread_mutex_unlock(&active->lock);
    sched_changed(f);
    return 0;
}
static int32_t thread_get_affinity(GuestThread *t, uint64_t *out)
{
    GuestThread *f = find_thread(t);
    if (!f) return ERR(ESRCH);
    if (!out) return ERR(EINVAL);
    pthread_mutex_lock(&active->lock);
    *out = f->attr.affinity;
    pthread_mutex_unlock(&active->lock);
    guest_write(out, sizeof(*out));
    return 0;
}
static int32_t thread_rename(GuestThread *t, const char *name)
{
    GuestThread *f = find_thread(t);
    if (!f) return ERR(ESRCH);
    if (!name) return ERR(EINVAL);
    char label[sizeof(f->name)] = {0};
    snprintf(label, sizeof(label), "%s", name);
    if (label[0] != '\0') {
        pthread_mutex_lock(&active->lock);
        memcpy(f->name, label, sizeof(label));
        pthread_mutex_unlock(&active->lock);
        if (f == current) {
            active->callbacks.set_label(label, active->callbacks.opaque);
            if (bb_switch_sampler_register) bb_switch_sampler_register(label);
        }
    }
    return 0;
}
static int32_t thread_equal(GuestThread *a, GuestThread *b) { return a == b; }

// libScePosix wrappers return positive errno instead of PS4 kernel errors.
static int32_t posix(int32_t result)
{ return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static int32_t posix_attr_init(ThreadAttr **a) { return posix(attr_init(a)); }
static int32_t posix_attr_destroy(ThreadAttr **a) { return posix(attr_destroy(a)); }
static int32_t posix_attr_set_detach(ThreadAttr **a, int v) { return posix(attr_set_detach(a, v)); }
static int32_t posix_attr_set_stack(ThreadAttr **a, uint64_t v) { return posix(attr_set_stack(a, v)); }
static int32_t posix_attr_set_param(ThreadAttr **a, const int *p) { return posix(attr_set_param(a, p)); }
static int32_t posix_create(GuestThread **out, ThreadAttr **a, uintptr_t entry, void *arg)
{ return posix(create(out, a, entry, arg, "posix")); }
static int32_t posix_create_name(GuestThread **out, ThreadAttr **a, uintptr_t entry,
                                 void *arg, const char *name)
{ return posix(create(out, a, entry, arg, name)); }
static int32_t posix_join(GuestThread *t, void **out) { return posix(thread_join(t, out)); }

#define IMPORT(nid, function) { nid, (uintptr_t)(function) }
// ---- Leaving for the launcher (bb_leave.h) ----

int bb_leave_active(void) { return bb_leaving(); }

// The locks this thread holds, newest last (bb_leave_lock_held). Past HELD_MAX they are only
// counted.
enum { HELD_MAX = 64 };
typedef struct {
    void (*release)(void *key);
    void *key;
} HeldLock;
static _Thread_local HeldLock held_locks[HELD_MAX];
static _Thread_local int held_count;

void bb_leave_lock_held(void (*release)(void *key), void *key)
{
    if (held_count < HELD_MAX) held_locks[held_count++] = (HeldLock){release, key};
    ++locks_held;
}

void bb_leave_lock_let_go(void *key)
{
    for (int i = held_count - 1; i >= 0; --i)
        if (held_locks[i].key == key) {
            for (int k = i + 1; k < held_count; ++k) held_locks[k - 1] = held_locks[k];
            --held_count;
            break;
        }
    if (locks_held > 0) --locks_held;
}

// A game thread about to end lets go of the game's locks it still holds, newest first, so
// the threads blocked on them get them and end at their own next call.
static void let_go_of_held_locks(void)
{
    while (held_count > 0) {
        const HeldLock lock = held_locks[--held_count];
        if (lock.release) lock.release(lock.key);
    }
    locks_held = 0;
}

static int is_main_thread(void)
{
    return atomic_load(&main_leave_set) && pthread_equal(pthread_self(), main_leave_host);
}

// A thread the leave ends: the game's main thread on its host thread, then (once main.c says
// so, bb_leave_set_main_only) every game thread.
static int leaving_thread(void)
{
    if (tls_in_gc_handler) return 0;
    GuestThread *thread = current;
    if (!thread) return 0;
    if (thread->host_owned) return is_main_thread();
    return !atomic_load(&main_only);
}

void bb_leave_set_main_only(int on) { atomic_store(&main_only, on != 0); }

int bb_leave_skip_wait(int may_hold)
{
    const int mode = bb_leaving();
    if (!mode || !leaving_thread()) return 0;
    // Only in the outermost port call: deeper, the game code between would carry on believing
    // it had the lock.
    if (bb_crash_port_depth && bb_crash_port_depth() > 1) return 0;
    if (mode != BB_LEAVE_FORCE && locks_held > may_hold) return 0;
    end_at_boundary = 1;
    return 1;
}

void bb_leave_at_boundary(void)
{
    const int mode = bb_leaving();
    if (!mode || !leaving_thread()) return;
    if (!end_at_boundary && mode != BB_LEAVE_FORCE && locks_held > 0) return;
    GuestThread *thread = current;
    if (!thread) return;
    if (!thread->host_owned) {
        end_at_boundary = 0;
        let_go_of_held_locks();
        thread->left = 1;
        thread->result = 0;
        longjmp(thread->exit_jump, 2);
    }
    if (is_main_thread()) {
        end_at_boundary = 0;
        let_go_of_held_locks();
        thread->left = 1;
        // The others end now, at their next call into the port whatever locks they hold: left
        // running, a failed call could come back to game code holding a lock (a Dantelion panic).
        atomic_store(&main_only, 0);
        bb_leave_set_mode(BB_LEAVE_FORCE);
        longjmp(*main_leave_point, 1);
    }
}

// bbcpu's fatal stop (bbcpu cpu.c bbcpu_fatal) during a leave: the game thread
// ends instead of the process (bbcpu's _exit(30)). The game is being thrown away by then, so a
// thread that goes wrong on its way out only has to stop. Returns when not leaving.
void bbcpu_fatal_leave(void)
{
    if (!bb_leaving()) return;
    GuestThread *thread = current;
    if (!thread) return;
    if (!thread->host_owned) {
        end_at_boundary = 0;
        let_go_of_held_locks();
        thread->left = 1;
        thread->result = 0;
        longjmp(thread->exit_jump, 2);
    }
    if (is_main_thread()) {
        end_at_boundary = 0;
        let_go_of_held_locks();
        thread->left = 1;
        atomic_store(&main_only, 0);
        bb_leave_set_mode(BB_LEAVE_FORCE);
        longjmp(*main_leave_point, 1);
    }
}

void bb_switch_thread_set_leave_point(jmp_buf *point)
{
    main_leave_point = point;
    main_leave_host = pthread_self();
    atomic_store(&main_leave_set, point != NULL);
}

void bb_leave_request(void) { atomic_store(&leave_requested, 1); }
int bb_leave_requested(void) { return atomic_load(&leave_requested); }

int bb_leave_wait_request(const atomic_int *done, unsigned ms)
{
    for (unsigned waited = 0;; waited += 20) {
        if (atomic_load(&leave_requested)) return 1;
        if (done && atomic_load(done)) return 0;
        if (waited >= ms) return 0;
        const struct timespec pause = {0, 20 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
}

void bb_leave_add_waker(void (*wake)(void))
{
    const int at = atomic_fetch_add(&waker_count, 1);
    if (at < MAX_WAKERS) wakers[at] = wake;
}

void bb_leave_wake_all(void)
{
    int count = atomic_load(&waker_count);
    if (count > MAX_WAKERS) count = MAX_WAKERS;
    for (int i = 0; i < count; ++i)
        if (wakers[i]) wakers[i]();
}

size_t bb_switch_thread_unfinished(char *names, size_t size)
{
    size_t count = 0, used = 0;
    if (names && size) names[0] = '\0';
    if (!active) return 0;
    pthread_mutex_lock(&active->lock);
    for (GuestThread *thread = active->threads; thread; thread = thread->next) {
        if (thread->host_owned || thread->finished) continue;
        ++count;
        if (names && used + 2 < size) {
            const int n = snprintf(names + used, size - used, "%s%s", used ? ", " : "",
                                   thread->name);
            if (n > 0) used += (size_t)n < size - used ? (size_t)n : size - used - 1;
        }
    }
    pthread_mutex_unlock(&active->lock);
    return count;
}

uintptr_t bb_switch_thread_resolve(const char *nid, int is_data, void *context)
{
    if (!nid || is_data || context != active) return 0;
    static const struct { const char *nid; uintptr_t function; } table[] = {
        IMPORT("aI+OeCz8xrQ#p#J", thread_self), IMPORT("EotR8a3ASf4#I#J", thread_self),
        IMPORT("9BcDykPmo1I#p#J", bb_switch_thread_errno_slot),
        IMPORT("6xVpy0Fdq+I#p#J", guest_sigprocmask), IMPORT("aPcyptbOiZs#p#J", guest_sigprocmask),
        IMPORT("nsYoNRywwNg#p#J", attr_init), IMPORT("62KCwEMmzcM#p#J", attr_destroy),
        IMPORT("x1X76arYMxU#p#J", attr_get), IMPORT("8+s5BzZjxSg#p#J", attr_get_affinity),
        IMPORT("UTXzJbWhhTE#p#J", attr_set_stack), IMPORT("-Wreprtu0Qs#p#J", attr_set_detach),
        IMPORT("4+h9EzwKF4I#p#J", attr_set_policy), IMPORT("DzES9hQF4f4#p#J", attr_set_param),
        IMPORT("3qxgM4ezETA#p#J", attr_set_affinity), IMPORT("eXbUSpEaTsA#p#J", attr_set_inherit),
        IMPORT("JaRMy+QcpeU#p#J", attr_get_detach), IMPORT("-fA+7ZlGDQs#p#J", attr_get_stack),
        IMPORT("Ru36fiTtJzA#p#J", attr_get_stackaddr), IMPORT("F+yfmduIBB8#p#J", attr_set_stackaddr),
        IMPORT("-quPa4SEJUw#p#J", attr_get_stack_full), IMPORT("Bvn74vj6oLo#p#J", attr_set_stack_full),
        IMPORT("FXPWHNk8Of0#p#J", attr_get_param), IMPORT("El+cQ20DynU#p#J", attr_set_guard),
        IMPORT("6UgtwV+0zb4#p#J", thread_create), IMPORT("onNY9Byn-W8#p#J", thread_join),
        IMPORT("4qGrR6eoP9Y#p#J", thread_detach), IMPORT("3kg7rT0NQIs#p#J", thread_exit),
        IMPORT("T72hz6ffq08#p#J", thread_yield), IMPORT("1tKyG7RlMJo#p#J", thread_get_prio),
        IMPORT("W0Hpm2X0uPE#p#J", thread_set_prio), IMPORT("bt3CTBKmGyI#p#J", thread_set_affinity),
        IMPORT("rcrVFJsQWRY#p#J", thread_get_affinity), IMPORT("GBUY7ywdULE#p#J", thread_rename),
        IMPORT("3PtV6p3QNX4#p#J", thread_equal),
        IMPORT("wtkt-teR1so#I#J", posix_attr_init), IMPORT("zHchY8ft5pk#I#J", posix_attr_destroy),
        IMPORT("E+tyo3lp5Lw#I#J", posix_attr_set_detach), IMPORT("2Q0z6rnBrTE#I#J", posix_attr_set_stack),
        IMPORT("euKRgm0Vn2M#I#J", posix_attr_set_param), IMPORT("OxhIB8LB-PQ#I#J", posix_create),
        IMPORT("Jmi+9w9u0E4#I#J", posix_create_name), IMPORT("h9CcP3J0oVM#I#J", posix_join),
        IMPORT("FJrT5LuUBAU#I#J", thread_exit),
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(*table); ++i)
        if (bb_nid_eq(nid, table[i].nid)) return table[i].function;
    return 0;
}

// Native-started guest threads for the online module (bb_switch_thread.h). Errors are the
// positive errno values its host interface expects.
static int32_t errno_of(int32_t result) { return result ? (int32_t)(result & 0xffff) : 0; }

int32_t bb_switch_thread_spawn_native(void **out, void *(*entry)(void *), void *argument,
                                      uint64_t stack, const char *name)
{
    if (!active || !out || !entry) return EINVAL;
    ThreadAttr *attr = NULL;
    int32_t result = attr_init(&attr);
    if (result) return errno_of(result);
    if (stack) attr_set_stack(&attr, stack);
    GuestThread *thread = NULL;
    result = create_thread(&thread, &attr, (uintptr_t)entry, entry, argument, name);
    attr_destroy(&attr);
    if (result) return errno_of(result);
    *out = thread;
    return 0;
}

int32_t bb_switch_thread_join_native(void *thread, void **result)
{
    return errno_of(thread_join(thread, result));
}

void bb_switch_thread_exit_native(void *value)
{
    thread_exit(value);
}
