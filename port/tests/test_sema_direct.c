/* The semaphores under load, for TLG_SEMA_DIRECT=1 and 0: many threads give and take with and without time limits; no token may be lost or made, and nobody may sleep on. */
#define _GNU_SOURCE
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define ABI __attribute__((sysv_abi))
static ABI int32_t (*create)(uint32_t *,const char *,uint32_t,int32_t,int32_t,const void *);
static ABI int32_t (*take)(uint32_t,int32_t,uint32_t *);
static ABI int32_t (*give)(uint32_t,int32_t);
static ABI int32_t (*cancel)(uint32_t,int32_t,int32_t *);
static ABI int32_t (*del)(uint32_t);
static uint32_t tokens,ping,pong,tight; static long given,taken,late,canceled; static volatile int stop;
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec; }
#define NEED(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
static void *giver(void *p) { unsigned seed=(unsigned)(uintptr_t)p; while (!stop) { int n=1+rand_r(&seed)%3; if (give(tokens,n)==0) __atomic_add_fetch(&given,n,__ATOMIC_RELAXED); for (volatile int i=rand_r(&seed)%3000;i>0;--i) {} } return NULL; }
static void *taker(void *p) {
    unsigned seed=(unsigned)(uintptr_t)p*77u;
    while (!stop) {
        int n=1+rand_r(&seed)%3; uint32_t us=(uint32_t)(rand_r(&seed)%60); int limit=rand_r(&seed)%4!=0;
        if (!limit) us=200000;
        int32_t r=take(tokens,n,&us);
        if (r==0) __atomic_add_fetch(&taken,n,__ATOMIC_RELAXED); else if ((r&0xff)==60) __atomic_add_fetch(&late,1,__ATOMIC_RELAXED); else if ((r&0xff)==85) __atomic_add_fetch(&canceled,1,__ATOMIC_RELAXED); else NEED(!"unknown answer");
    }
    return NULL;
}
static void *short_lived(void *p) { (void)p; uint32_t us=30; take(tight,1,&us); return NULL; } /* threads that end right after a wait: their waker may come late */
static void *partner(void *p) { long n=(long)p; for (long i=0;i<n;++i) { NEED(take(ping,1,NULL)==0); NEED(give(pong,1)==0); } return NULL; }
int main(void) {
    runtime_start(1);
    create=(void *)runtime_resolve("188x57JYp0g#libkernel",0); take=(void *)runtime_resolve("Zxa0VhQVTsk#libkernel",0); give=(void *)runtime_resolve("4czppHBiriw#libkernel",0);
    cancel=(void *)runtime_resolve("4DM06U2BNEY#libkernel",0); del=(void *)runtime_resolve("R1Jvn8bSCW8#libkernel",0);
    NEED(create && take && give && cancel && del);
    NEED(!create(&tokens,"tokens",1,0,1000000,NULL)); NEED(!create(&ping,"ping",1,0,1,NULL)); NEED(!create(&pong,"pong",1,0,1,NULL)); NEED(!create(&tight,"tight",1,0,1,NULL));
    pthread_t t[24]; for (long i=0;i<24;++i) NEED(!pthread_create(&t[i],NULL,i<8 ? giver : taker,(void *)(i+1)));
    uint64_t end=now()+4000000000u; while (now()<end) { pthread_t x; NEED(!pthread_create(&x,NULL,short_lived,NULL)); give(tight,1); NEED(!pthread_join(x,NULL)); if (now()%7==0) cancel(tight,0,NULL); }
    stop=1; for (int i=0;i<24;++i) NEED(!pthread_join(t[i],NULL));
    long left=0; while (take(tokens,1,&(uint32_t){0})==0) ++left; /* what is there without waiting */
    printf("given %ld, taken %ld, left %ld, too late %ld\n",given,taken,left,late); NEED(given==taken+left);
    const long n=200000; pthread_t x; NEED(!pthread_create(&x,NULL,partner,(void *)n)); uint64_t a=now();
    for (long i=0;i<n;++i) { NEED(give(ping,1)==0); NEED(take(pong,1,NULL)==0); }
    NEED(!pthread_join(x,NULL)); printf("there and back %.2f us\n",(double)(now()-a)/1000/(double)n);
    NEED(!create(&ping,"gone",1,0,1,NULL)); NEED(!del(ping)); NEED(take(ping,1,NULL)!=0); puts("PASS semaphores under load"); return 0;
}
