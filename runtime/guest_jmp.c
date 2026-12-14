// setjmp and longjmp of the guest (libpng's and FreeType's error exits). Lifted functions are C functions on the host
// stack, so a guest longjmp has to leave the host frames too. recomp/gen.py turns each direct call of setjmp into
//     c->x[30] = return address; plat_jmp_save(rt_setjmp(c));
// in a function that keeps every guest register in the Cpu. rt_setjmp records what musl's setjmp stores (X19-X30, SP,
// D8-D15) next to a host jump buffer, under the address of the guest's jmp_buf; longjmp puts the registers back, sets
// X0 and comes back out of that plat_jmp_save. A jmp_buf whose function has returned must not be jumped to, as in C.
#include <stdint.h>
#include <string.h>

#include "cpu.h"
#include "host.h"
#include "platform/platform.h"

#define SLOTS 256   // live jump buffers: libpng keeps one per read struct, FreeType one per glyph rendered

typedef struct {
    PlatJmp host;          // first: its vectors need the array's alignment
    uint64_t buf, used;    // the guest's jmp_buf (0: free) and the tick of the last setjmp on it
    Cpu *c;
    uint64_t x[12], sp, d[8];
} __attribute__((aligned(64))) GuestJmp;

static GuestJmp slots[SLOTS];
static uint64_t tick;
static PlatMutex lock = PLAT_MUTEX_INIT;

void *rt_setjmp(Cpu *c) {
    uint64_t buf = c->x[0];
    plat_mutex_lock(&lock);
    GuestJmp *j = NULL, *oldest = &slots[0];
    for (int i = 0; i < SLOTS && !j; i++) {
        if (slots[i].buf == buf) j = &slots[i];
        else if (slots[i].used < oldest->used) oldest = &slots[i];
    }
    if (!j) j = oldest;
    j->buf = buf;
    j->used = ++tick;
    j->c = c;
    memcpy(j->x, &c->x[19], sizeof j->x);
    j->sp = c->sp;
    for (int i = 0; i < 8; i++) j->d[i] = (uint64_t)c->v[8 + i];
    plat_mutex_unlock(&lock);
    c->x[0] = 0;
    return &j->host;
}

static void ov_setjmp(Cpu *c) {
    char d[128];
    rt_fatal("setjmp reached through a pointer or a jump (from %s): gen.py handles direct calls only",
             ldr_describe(c->x[30] - 4, d, sizeof d));
}

static void ov_longjmp(Cpu *c) {
    uint64_t buf = c->x[0];
    uint32_t v = (uint32_t)c->x[1];
    plat_mutex_lock(&lock);
    GuestJmp *j = NULL;
    for (int i = 0; i < SLOTS && !j; i++)
        if (slots[i].buf == buf && slots[i].c == c) j = &slots[i];
    if (!j) {
        char d[128];
        rt_fatal("longjmp to %#llx from %s: no setjmp of this thread recorded it", (unsigned long long)buf,
                 ldr_describe(c->x[30] - 4, d, sizeof d));
    }
    memcpy(&c->x[19], j->x, sizeof j->x);
    c->sp = j->sp;
    for (int i = 0; i < 8; i++) c->v[8 + i] = j->d[i];
    c->x[0] = v ? v : 1;
    plat_mutex_unlock(&lock);
    plat_jmp_go(&j->host);
}

HOST_OVERRIDE("setjmp", ov_setjmp);
HOST_OVERRIDE("_setjmp", ov_setjmp);
HOST_OVERRIDE("longjmp", ov_longjmp);
HOST_OVERRIDE("_longjmp", ov_longjmp);
