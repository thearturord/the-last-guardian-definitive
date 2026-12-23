/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order.
 *
 * Fast mode (issue #41, reported by @thearturord; on by default, TLG_SEMA_FAST=0 turns it off, read once): every semaphore has its own lock and is found by its ID in a table without a lock; a blocking wait
 * uses its thread's condition variable (made once per thread) and reads no environment variable. Without it, one lock serves every
 * semaphore and each call searches the list of all of them (about 25 ms per frame of game thread time waiting for that lock).
 * Measured 2026-11-14 on s14_CondorClash ch_020: +3% on an RX 9060 XT, +4.8% on a 5090 PC limited to 4 cores at half clock. A deleted semaphore's memory is kept in the fast mode (a thread that found it just before the delete still locks it). */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#endif
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
/* Profiler hooks of the original fix (issue #41): the profiler is not in this build, so they do nothing. */
#define OS_PROF(var,name) void *var=NULL
static inline void *tlggpu_prof_site(const char *n,int g) { (void)n; (void)g; return NULL; }
static inline void *tlggpu_prof_enter(void *s) { return s; }
static inline void tlggpu_prof_leave(void *p) { (void)p; }
typedef struct Waiter {
    int32_t need, result;
    int done;
    pthread_cond_t event;  /* the slow path's condition variable, made for this wait */
    pthread_cond_t *wake;  /* the condition variable a signal wakes (&event, or the waiting thread's own in the fast path) */
    uint64_t signaled_tsc; /* K4 meters: when a signal handed this waiter its count */
    uint32_t *word, turn;  /* TLG_SEMA_DIRECT: the waiting thread's own wake word (NULL: the condition variable above) and the number that ends this wait */
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    int hk; /* Havok probe: named hkSemaphore */
    char name[32];
    Waiter *first;
    struct Sema *next;
    pthread_mutex_t mu; /* TLG_SEMA_FAST: guards count, waiters and deleted of this semaphore */
} Sema;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static Sema *registry;
static uint32_t next_id=1;
static size_t created, deleted, acquired, signaled, timed_out;
/* K4 hand-off test (design review 2026-12-01, fast path only): meters in TSC cycles, and a spin before a wait blocks (runtime_sema_spin_cycles, 0 = off,
 * set live by the GPU library's /test_delay?sema_spin=us). Test only. */
static volatile uint64_t runtime_sema_spin_cycles;
enum { M_SIGNALS, M_SIGNAL_CYCLES, M_WAKES, M_BLOCKS, M_BLOCK_CYCLES, M_WAKE_LATENCY_CYCLES, M_SPIN_HITS, M_SPIN_CYCLES, M_WAITS, M_COUNT };
/* Havok probe (TLG_HAVOK_PROBE=1, read once; off: nothing is counted): per thread kind (0 other, 1 HavokWorkerThread, 2 workerThread*, 3 main)
 * blocking semaphore waits, hkSemaphore waits / wake latency / signals, contended mutexes and yields, in TSC cycles; plus the yields by guest
 * call site. Appended to the K4 meters (sema_meters index M_COUNT on). Diagnostic only: it changes no wait. */
enum { HK_KINDS=4, K_SEMA_BLOCKS=0, K_SEMA_BLOCK_CYC, K_HK_BLOCKS, K_HK_BLOCK_CYC, K_HK_WAKE_CYC, K_HK_NOWAIT, K_HK_SIGNALS, K_HK_SIGNAL_WOKE,
       K_MUTEX_CONT, K_MUTEX_CYC, K_YIELDS, K_YIELD_CYC, K_COUNT, YIELD_SITES=8 };
#define METERS_N (M_COUNT+HK_KINDS*K_COUNT+YIELD_SITES*3)
static uint64_t meters[METERS_N];
/* C7 M2/O3d (TEST, off: TLG_STATS_PERTHREAD=1, live /test_delay?stats_perthread=0/1, shared with the worker counters): the always-on semaphore meters
 * and the mutex/condvar/semaphore statistics go to a cache-line aligned slot of the calling thread instead of process-wide counters (sums reported;
 * both modes add to the same totals). A thread past the last slot keeps the shared counters. */
#define RT_PT_SLOTS 128
typedef struct { uint64_t m[METERS_N]; uint64_t c[RT_PT_COUNT]; } __attribute__((aligned(64))) PtSlot;
static PtSlot pt_slots[RT_PT_SLOTS];
static unsigned pt_next;
static volatile uint64_t reject_ctl[4];
static PtSlot *pt_mine(void) {
    static _Thread_local PtSlot *mine;
    static _Thread_local int tried;
    if (!tried) { tried=1; unsigned i=__atomic_fetch_add(&pt_next,1,__ATOMIC_RELAXED); mine=i<RT_PT_SLOTS ? &pt_slots[i] : NULL; }
    return mine;
}
static inline PtSlot *pt_on(void) { return __atomic_load_n(&reject_ctl[3],__ATOMIC_RELAXED) ? pt_mine() : NULL; }
static void meter(int i,uint64_t v) {
    PtSlot *p=pt_on();
    if (p) { __atomic_store_n(&p->m[i],__atomic_load_n(&p->m[i],__ATOMIC_RELAXED)+v,__ATOMIC_RELAXED); return; } /* single writer */
    __atomic_add_fetch(&meters[i],v,__ATOMIC_RELAXED);
}
void runtime_pt_add(int idx,size_t *shared,int atomic) {
    PtSlot *p=pt_on();
    if (p) { __atomic_store_n(&p->c[idx],__atomic_load_n(&p->c[idx],__ATOMIC_RELAXED)+1,__ATOMIC_RELAXED); return; }
    if (atomic) __atomic_add_fetch(shared,1,__ATOMIC_RELAXED); else ++*shared;
}
size_t runtime_pt_total(int idx) {
    size_t t=0;
    for (int i=0;i<RT_PT_SLOTS;++i) t+=__atomic_load_n(&pt_slots[i].c[idx],__ATOMIC_RELAXED);
    return t;
}
static void sema_meters(uint64_t *out,int n) {
    for (int i=0;i<n && i<METERS_N;++i) {
        uint64_t v=__atomic_load_n(&meters[i],__ATOMIC_RELAXED);
        for (int k=0;k<RT_PT_SLOTS;++k) v+=__atomic_load_n(&pt_slots[k].m[i],__ATOMIC_RELAXED);
        out[i]=v;
    }
}
int runtime_havok_probe_on(void) {
    static int on=-1;
    int v=__atomic_load_n(&on,__ATOMIC_RELAXED);
    if (v<0) { const char *e=getenv("TLG_HAVOK_PROBE"); v=e && *e=='1'; __atomic_store_n(&on,v,__ATOMIC_RELAXED); }
    return v;
}
static int thread_kind(void) {
    static _Thread_local int kind=-1;
    if (kind<0) {
        const char *n=runtime_thread_current_name();
        kind=!strncmp(n,"HavokWorker",11) ? 1 : !strncmp(n,"workerThread",12) ? 2 : !strcmp(n,"main") ? 3 : 0;
    }
    return kind;
}
void runtime_kind_meter(int k,uint64_t v) { meter(M_COUNT+thread_kind()*K_COUNT+k,v); }
void runtime_mutex_meter(uint64_t cycles) { runtime_kind_meter(K_MUTEX_CONT,1); runtime_kind_meter(K_MUTEX_CYC,cycles); }
/* a yield by the guest (scePthreadYield): counted per call site (the return address), first come first served in 8 slots */
void runtime_yield_meter(uintptr_t site,uint64_t cycles) {
    runtime_kind_meter(K_YIELDS,1); runtime_kind_meter(K_YIELD_CYC,cycles);
    uint64_t *t=&meters[M_COUNT+HK_KINDS*K_COUNT];
    for (int i=0;i<YIELD_SITES;++i) {
        uint64_t a=__atomic_load_n(&t[3*i],__ATOMIC_RELAXED);
        if (!a) { uint64_t z=0; if (__atomic_compare_exchange_n(&t[3*i],&z,(uint64_t)site,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) a=site; else a=z; }
        if (a==(uint64_t)site) { __atomic_add_fetch(&t[3*i+1],1,__ATOMIC_RELAXED); __atomic_add_fetch(&t[3*i+2],cycles,__ATOMIC_RELAXED); return; }
    }
}
static Sema *find(uint32_t id) {
    for (Sema *s=registry;s;s=s->next) if (s->id==id) return s;
    return NULL;
}
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
/* Waits use this clock for their deadlines. winpthreads condition variables accept only
 * CLOCK_REALTIME (pthread_condattr_setclock(CLOCK_MONOTONIC) fails with EINVAL). */
#ifdef _WIN32
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static int fast_mode(void) {
    static int mode=-1;
    int m=__atomic_load_n(&mode,__ATOMIC_RELAXED);
    if (m<0) {
        const char *e=getenv("TLG_SEMA_FAST");
        m=!(e && *e=='0');
        __atomic_store_n(&mode,m,__ATOMIC_RELAXED);
    }
    return m;
}
static int trace_waits(void) {
    static int trace=-1;
    int t=__atomic_load_n(&trace,__ATOMIC_RELAXED);
    if (t<0) { t=getenv("TLG_TRACE_SEMA")!=NULL; __atomic_store_n(&trace,t,__ATOMIC_RELAXED); }
    return t;
}
/* The fast path's table: IDs 1 to TABLE_PAGES*TABLE_PAGE-1 in pages made on demand under `lock` and never freed; a slot holds the
 * semaphore while it exists. Higher IDs are looked up in the list under `lock` (the semaphore itself is never freed in the fast path). */
#define TABLE_PAGE 1024u
#define TABLE_PAGES 1024u
static Sema **table[TABLE_PAGES];
static Sema *lookup_fast(uint32_t id) {
    if (id<TABLE_PAGE*TABLE_PAGES) {
        Sema **page=__atomic_load_n(&table[id/TABLE_PAGE],__ATOMIC_ACQUIRE);
        return page ? __atomic_load_n(&page[id%TABLE_PAGE],__ATOMIC_ACQUIRE) : NULL;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    pthread_mutex_unlock(&lock);
    return s;
}
/* under `lock` */
static void publish_fast(uint32_t id,Sema *s) {
    if (id>=TABLE_PAGE*TABLE_PAGES) return;
    Sema **page=table[id/TABLE_PAGE];
    if (!page) {
        page=calloc(TABLE_PAGE,sizeof(*page));
        if (!page) { fputs("STOP: semaphore table: out of memory\n",stderr); exit(21); }
        __atomic_store_n(&table[id/TABLE_PAGE],page,__ATOMIC_RELEASE);
    }
    __atomic_store_n(&page[id%TABLE_PAGE],s,__ATOMIC_RELEASE);
}
static pthread_cond_t *thread_wake(void) {
    static _Thread_local pthread_cond_t wake;
    static _Thread_local int made;
    if (!made) {
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&wake,&attr));
        host_check(pthread_condattr_destroy(&attr));
        made=1;
    }
    return &wake;
}
/* TLG_SEMA_DIRECT=1 (off by default, Linux): a signal wakes its waiters after it gave the semaphore's lock back, and the woken thread does not take that lock again. With the condition variable
 * the woken thread needs the lock its waker still holds, sleeps a second time on it and has to be woken twice. Who gets the tokens, and in which order, is decided under the lock as before.
 * Every thread has one wake word, never freed (its waker may touch it after the thread went on or ended). Each wait has a number, one more than the thread's last; the word holds the newest
 * number whose wait is over and only grows, so a waker that comes late (the wait timed out meanwhile) ends no other wait. For tests: live by a spin setting from 2^60 to 2^61. */
#ifdef __linux__
static uint32_t *thread_word(void) {
    static _Thread_local uint32_t *word;
    if (!word) {
        word=aligned_alloc(64,64);
        if (!word) { fputs("STOP: semaphore wake word: out of memory\n",stderr); exit(21); }
        memset(word,0,64);
    }
    return word;
}
static int direct_mode(void) {
    static int mode=-1;
    int m=__atomic_load_n(&mode,__ATOMIC_RELAXED);
    if (m<0) { const char *e=getenv("TLG_SEMA_DIRECT"); m=e && *e=='1'; __atomic_store_n(&mode,m,__ATOMIC_RELAXED); }
    return m || __atomic_load_n(&runtime_sema_spin_cycles,__ATOMIC_RELAXED)>>60==1;
}
static void word_give(uint32_t *word,uint32_t turn) {
    uint32_t v=__atomic_load_n(word,__ATOMIC_RELAXED);
    while ((int32_t)(turn-v)>0) if (__atomic_compare_exchange_n(word,&v,turn,1,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {
        syscall(SYS_futex,word,FUTEX_WAKE_PRIVATE,1,NULL,NULL,0);
        return;
    }
}
/* until the word reaches `turn`: 1, or until `end` (CLOCK_MONOTONIC; NULL: no limit): 0 */
static int word_wait(uint32_t *word,uint32_t turn,const struct timespec *end) {
    for (;;) {
        const uint32_t v=__atomic_load_n(word,__ATOMIC_ACQUIRE);
        if ((int32_t)(v-turn)>=0) return 1;
        if (syscall(SYS_futex,word,FUTEX_WAIT_BITSET_PRIVATE,v,end,NULL,FUTEX_BITSET_MATCH_ANY)==-1) {
            if (errno==ETIMEDOUT) return 0;
            if (errno!=EAGAIN && errno!=EINTR) host_check(errno);
        }
    }
}
#else
static int direct_mode(void) { return 0; }
#endif
/* TLG_LOCK_SPIN=N (0 = off, the default; 40 is about a microsecond): most locks of the game and of its semaphores are held for well under a microsecond, but a thread that finds one taken went to
 * sleep in the kernel at once and had to be woken by the holder. It looks N times first. For tests: live, 40 looks, by a spin setting in the upper half of 2^60 to 2^61. */
int runtime_lock_soon(pthread_mutex_t *m) {
#ifdef __linux__
    static int looks=-1;
    int n=__atomic_load_n(&looks,__ATOMIC_RELAXED);
    if (n<0) { const char *e=getenv("TLG_LOCK_SPIN"); n=e ? atoi(e) : 0; if (n<0) n=0; __atomic_store_n(&looks,n,__ATOMIC_RELAXED); }
    if (!n && __atomic_load_n(&runtime_sema_spin_cycles,__ATOMIC_RELAXED)>>59==3) n=40;
    for (int i=0;i<n;++i) {
        _mm_pause();
        if (!__atomic_load_n(&m->__data.__lock,__ATOMIC_RELAXED) && !pthread_mutex_trylock(m)) return 1;
    }
#else
    (void)m;
#endif
    return 0;
}
static void sema_lock(Sema *s) { if (pthread_mutex_trylock(&s->mu) && !runtime_lock_soon(&s->mu)) pthread_mutex_lock(&s->mu); }
typedef struct { uint32_t *word, turn; } Wake;
#define WAKES 32
/* under the semaphore's lock: the waiter is done; wake it now (condition variable) or with the others once the lock is free. Nothing of a direct waiter may be read after its wake */
static void wake_later(Waiter *w,Wake *list,int *n) {
    if (!w->word) { host_check(pthread_cond_signal(w->wake)); return; }
#ifdef __linux__
    if (*n<WAKES) { list[*n].word=w->word; list[(*n)++].turn=w->turn; }
    else word_give(w->word,w->turn);
#endif
}
static void wake_listed(const Wake *list,int n) {
#ifdef __linux__
    for (int i=0;i<n;++i) word_give(list[i].word,list[i].turn);
#else
    (void)list; (void)n;
#endif
}
static int32_t wait_count_fast(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t frame) {
    static void *wait_site,*poll_site;
    if (!wait_site) { poll_site=tlggpu_prof_site("os.sem_poll",1); wait_site=tlggpu_prof_site("os.sem_wait",1); }
    void *p_call=tlggpu_prof_enter(block ? wait_site : poll_site);
    Sema *s=lookup_fast(id);
    if (!s) { tlggpu_prof_leave(p_call); return ERR(3); }
    if (block) meter(M_WAITS,1);
    uint64_t spin=block ? __atomic_load_n(&runtime_sema_spin_cycles,__ATOMIC_RELAXED) : 0;
    if (spin>>60==1) spin=0; /* (direct wake for a test, no spin) */
    if (spin>>63) { /* K8: bit 63 = only the game's "main" thread spins (the engine's task manager) */
        static _Thread_local int is_main=-1;
        if (is_main<0) {
            is_main=!strcmp(runtime_thread_current_name(),"main"); /* the guest name (runtime_thread_attach_main) */
        }
        spin=is_main ? spin&~(UINT64_C(1)<<63) : 0;
    }
    if (spin>>62==1) spin=s->hk ? spin&~(UINT64_C(1)<<62) : 0; /* Havok research (/test_delay?hk_spin=us): bit 62 = only hkSemaphore waits spin */
    if (spin && __atomic_load_n(&s->count,__ATOMIC_RELAXED)<need) { /* K4: spin on the count before taking the lock and maybe sleeping */
        const uint64_t t0=__rdtsc(), end=t0+spin;
        int hit=0;
        while (__rdtsc()<end) {
            if (__atomic_load_n(&s->count,__ATOMIC_RELAXED)>=need) { hit=1; break; }
            _mm_pause();
        }
        meter(M_SPIN_CYCLES,__rdtsc()-t0);
        if (hit) meter(M_SPIN_HITS,1);
    }
    OS_PROF(p_lock,"os.sem_lock_own (the semaphore's own lock, TLG_SEMA_FAST)");
    sema_lock(s);
    tlggpu_prof_leave(p_lock);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; runtime_pt_add(RT_PT_SEM_ACQUIRED,&acquired,1); if (block && s->hk && runtime_havok_probe_on()) runtime_kind_meter(K_HK_NOWAIT,1); }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) { result=ERR(60); __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED); }
    else {
        if (trace_waits()) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count);
        Waiter w={.need=need};
#ifdef __linux__
        if (direct_mode()) {
            static _Thread_local uint32_t turns;
            w.word=thread_word(); w.turn=++turns;
        } else
#endif
        w.wake=thread_wake();
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",(const void *)(uintptr_t)id,s->name,NULL,frame);
        OS_PROF(p_blocked,"wait.os_sem_blocked (game thread: a kernel semaphore has no count)");
        const uint64_t blocked_at=__rdtsc();
#ifdef __linux__
        if (w.word) {
            pthread_mutex_unlock(&s->mu);
            if (!word_wait(w.word,w.turn,timeout ? &end : NULL)) { /* too late, unless a signal came in just now */
                pthread_mutex_lock(&s->mu);
                if (!w.done) {
                    Waiter **p=&s->first;
                    while (*p!=&w) p=&(*p)->next;
                    *p=w.next; w.result=ERR(60); w.done=1; __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED);
                }
                pthread_mutex_unlock(&s->mu);
            }
        } else
#endif
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(w.wake,&s->mu,&end) : pthread_cond_wait(w.wake,&s->mu);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED);
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        tlggpu_prof_leave(p_blocked);
        {
            const uint64_t resumed=__rdtsc();
            meter(M_BLOCKS,1); meter(M_BLOCK_CYCLES,resumed-blocked_at);
            if (w.signaled_tsc && resumed>w.signaled_tsc) meter(M_WAKE_LATENCY_CYCLES,resumed-w.signaled_tsc);
            if (runtime_havok_probe_on()) {
                runtime_kind_meter(K_SEMA_BLOCKS,1); runtime_kind_meter(K_SEMA_BLOCK_CYC,resumed-blocked_at);
                if (s->hk) {
                    runtime_kind_meter(K_HK_BLOCKS,1); runtime_kind_meter(K_HK_BLOCK_CYC,resumed-blocked_at);
                    if (w.signaled_tsc && resumed>w.signaled_tsc) runtime_kind_meter(K_HK_WAKE_CYC,resumed-w.signaled_tsc);
                }
            }
        }
        runtime_wait_end();
        result=w.result;
        if (!result) runtime_pt_add(RT_PT_SEM_ACQUIRED,&acquired,1);
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        if (w.word) { tlggpu_prof_leave(p_call); return result; } /* (the lock is free already) */
    }
    pthread_mutex_unlock(&s->mu);
    tlggpu_prof_leave(p_call);
    return result;
}
static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n",stderr); exit(21); }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    pthread_mutex_lock(&lock);
    if (next_id==UINT32_MAX) { pthread_mutex_unlock(&lock); free(s); return ERR(28); }
    snprintf(s->name,sizeof(s->name),"%s",name);
    s->hk=!strcmp(s->name,"hkSemaphore");
    s->id=next_id++; s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    host_check(pthread_mutex_init(&s->mu,NULL));
    s->next=registry; registry=s; *out=s->id; __atomic_add_fetch(&created,1,__ATOMIC_RELAXED);
    if (fast_mode()) publish_fast(s->id,s);
    printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    if (runtime_verbose()) printf("Verbose: semaphore id=%u name \"%s\" created (%zu so far)\n",s->id,s->name,created);
    pthread_mutex_unlock(&lock);
    return 0;
}
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t frame) {
    if (fast_mode()) return wait_count_fast(id,need,timeout,block,frame);
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; ++acquired; }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) {
        result=ERR(60); ++timed_out;
        if (runtime_verbose() && (timed_out<=64 || !(timed_out%1000))) fprintf(stderr,"Verbose: semaphore %u (%s) timed out at once (zero timeout), timeout #%zu\n",id,s->name,timed_out);
    }
    else {
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        static int trace_sema=-1;
        static unsigned verbose_waits;
        if (trace_sema<0) trace_sema=getenv("TLG_TRACE_SEMA")!=NULL;
        /* Detailed log mode caps this trace at 2000 lines; TLG_TRACE_SEMA alone stays unlimited. */
        if (trace_sema && (!runtime_verbose() || ++verbose_waits<=2000)) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        Waiter w={.need=need};
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event,&attr));
        host_check(pthread_condattr_destroy(&attr));
        w.wake=&w.event;
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",(const void *)(uintptr_t)id,s->name,NULL,frame);
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(&w.event,&lock,&end) : pthread_cond_wait(&w.event,&lock);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; ++timed_out;
                if (runtime_verbose() && (timed_out<=64 || !(timed_out%1000))) fprintf(stderr,"Verbose: semaphore %u (%s) wait timed out after %u us, timeout #%zu\n",id,s->name,timeout ? *timeout : 0,timed_out);
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        runtime_wait_end();
        result=w.result;
        if (!result) ++acquired;
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        host_check(pthread_cond_destroy(&w.event));
        if (!--s->active && s->deleted) free(s);
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) { return wait_count(id,need,timeout,1,RUNTIME_GUEST_FRAME()); }
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return wait_count(id,need,NULL,0,0); }
/* C7c.1 O3c (TEST, off: TLG_SEMA_REJECT_FAST=1, live /test_delay?sema_reject=0/1): a signal that cannot fit (count > maximum - count) is refused before the
 * semaphore's lock is taken. The engine's workers signal the manager semaphore (maximum 1) between jobs; most of those find it full. The refusal is the
 * same error the locked path returns; it is decided on a count read without the lock, i.e. at the moment of that read instead of at the lock. A deleted
 * semaphore or a fitting signal takes the locked path as before. ctl: [0] on, [1] fast refusals, [2] refusals on the locked path (both modes), [3] per-thread statistics (M2/O3d). */
static void reject_init(void) {
    static int done;
    if (__atomic_exchange_n(&done,1,__ATOMIC_ACQ_REL)) return;
    const char *e=getenv("TLG_SEMA_REJECT_FAST");
    if (e && *e=='1') __atomic_store_n(&reject_ctl[0],1,__ATOMIC_RELAXED);
    e=getenv("TLG_STATS_PERTHREAD");
    if (e && *e=='1') __atomic_store_n(&reject_ctl[3],1,__ATOMIC_RELAXED);
}
void runtime_sema_reject_hooks(volatile uint64_t **ctl) { reject_init(); *ctl=reject_ctl; }
static int32_t signal_fast(uint32_t id,int32_t count) {
    const uint64_t t0=__rdtsc();
    Sema *s=lookup_fast(id);
    if (!s) return ERR(3);
    if (__atomic_load_n(&reject_ctl[0],__ATOMIC_RELAXED) && count>0 && !__atomic_load_n(&s->deleted,__ATOMIC_RELAXED)
        && count>__atomic_load_n(&s->maximum,__ATOMIC_RELAXED)-__atomic_load_n(&s->count,__ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&reject_ctl[1],1,__ATOMIC_RELAXED);
        meter(M_SIGNALS,1); meter(M_SIGNAL_CYCLES,__rdtsc()-t0);
        return ERR(22);
    }
    OS_PROF(p_lock,"os.sem_lock_own (the semaphore's own lock, TLG_SEMA_FAST)");
    Wake later[WAKES]; int n_later=0;
    sema_lock(s);
    tlggpu_prof_leave(p_lock);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) { result=ERR(22); __atomic_add_fetch(&reject_ctl[2],1,__ATOMIC_RELAXED); }
    else {
        s->count+=count; runtime_pt_add(RT_PT_SEM_SIGNALED,&signaled,1);
        Waiter **p=&s->first;
        int woke=0;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next;
            w->signaled_tsc=__rdtsc(); w->done=1; meter(M_WAKES,1); ++woke;
            wake_later(w,later,&n_later);
        }
        if (s->hk && runtime_havok_probe_on()) { runtime_kind_meter(K_HK_SIGNALS,1); if (woke) runtime_kind_meter(K_HK_SIGNAL_WOKE,woke); }
    }
    pthread_mutex_unlock(&s->mu);
    wake_listed(later,n_later);
    meter(M_SIGNALS,1); meter(M_SIGNAL_CYCLES,__rdtsc()-t0);
    return result;
}
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    if (runtime_timeline.signal) runtime_timeline.signal(7,(const void *)(uintptr_t)id); /* VKB: the frame timeline's guest signals */
    if (fast_mode()) return signal_fast(id,count);
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; ++signaled;
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1;
            host_check(pthread_cond_signal(w->wake));
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int32_t wake_all(Sema *s,int32_t result) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; w->done=1; ++count;
#ifdef __linux__
        if (w->word) { word_give(w->word,w->turn); continue; }
#endif
        host_check(pthread_cond_signal(w->wake));
    }
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    if (fast_mode()) {
        Sema *s=lookup_fast(id);
        if (!s) return ERR(3);
        pthread_mutex_lock(&s->mu);
        int32_t result=0;
        if (s->deleted) result=ERR(3);
        else if (count>s->maximum) result=ERR(22);
        else {
            int32_t n=wake_all(s,ERR(85));
            if (waiters) *waiters=n;
            s->count=count<0 ? s->initial : count;
        }
        pthread_mutex_unlock(&s->mu);
        return result;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85));
        if (waiters) *waiters=n;
        s->count=count<0 ? s->initial : count;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    pthread_mutex_lock(&lock);
    Sema **p=&registry;
    while (*p && (*p)->id!=id) p=&(*p)->next;
    if (!*p) { pthread_mutex_unlock(&lock); return ERR(3); }
    if (fast_mode()) {
        /* out of the list and the table first; a thread that found it before sees `deleted` under its lock; the memory is kept */
        Sema *s=*p; *p=s->next;
        publish_fast(id,NULL);
        __atomic_add_fetch(&deleted,1,__ATOMIC_RELAXED);
        pthread_mutex_unlock(&lock);
        pthread_mutex_lock(&s->mu);
        s->deleted=1;
        wake_all(s,ERR(13));
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    Sema *s=*p; *p=s->next; s->deleted=1; ++deleted;
    if (runtime_verbose()) printf("Verbose: semaphore id=%u (%s) deleted, %zu deleted so far\n",id,s->name,deleted);
    wake_all(s,ERR(13));
    if (!s->active) free(s);
    pthread_mutex_unlock(&lock);
    return 0;
}
/* The game's signal for host code (the GPU library, tlggpu_set_game_sema_signal): the same as the game's call. */
int32_t runtime_sema_signal(uint32_t id, int32_t count) { return sem_signal(id,count); }
/* K4: the meters and the spin setting for the GPU library's test endpoint (tlggpu_set_sema_test) */
void runtime_sema_test_hooks(void (**meters_fn)(uint64_t *,int),volatile uint64_t **spin) { *meters_fn=sema_meters; *spin=&runtime_sema_spin_cycles; }
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    if (fast_mode()) {
        Sema *s=lookup_fast(id); unsigned n=0;
        if (!s) return 0;
        pthread_mutex_lock(&s->mu);
        if (!s->deleted) for (Waiter *w=s->first;w;w=w->next) ++n;
        pthread_mutex_unlock(&s->mu);
        return n;
    }
    pthread_mutex_lock(&lock);
    Sema *s=find(id); unsigned n=0;
    if (s) for (Waiter *w=s->first;w;w=w->next) ++n;
    pthread_mutex_unlock(&lock);
    return n;
}
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#libkernel")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#libkernel")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#libkernel")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#libkernel")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#libkernel")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#libkernel")) return (uintptr_t)sem_delete;
    return 0;
}
void runtime_sema_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created,deleted,acquired+runtime_pt_total(RT_PT_SEM_ACQUIRED),signaled+runtime_pt_total(RT_PT_SEM_SIGNALED),timed_out);
    pthread_mutex_unlock(&lock);
}

