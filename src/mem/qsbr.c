/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#include "mem/qsbr.h"
#include "mem/sys.h"
#include "core/platform.h"   /* RAY_CPU_RELAX */
#include <stdatomic.h>
#include <string.h>

/* Epochs are drawn from one counter, in one total order (seq_cst) with the
 * stores that unlink what is retired: a request whose begin epoch is above
 * an object's retire epoch began after the object was unlinked and cannot
 * have read it. */
static _Atomic(bool)     g_on;
static _Atomic(uint64_t) g_epoch = 1;
static _Atomic(uint64_t)* g_active;          /* [g_cap]; 0 = idle */
static _Atomic(int)      g_nslots;
static int               g_cap;

typedef struct { ray_t* v; uint64_t epoch; void (*fin)(ray_t*); } qsbr_ent_t;
static atomic_flag g_lock = ATOMIC_FLAG_INIT;
static qsbr_ent_t* g_ents;      /* retired, oldest first */
static int64_t     g_n, g_ents_cap;

static void q_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lock, memory_order_acquire)) RAY_CPU_RELAX(); }
static void q_unlock(void) { atomic_flag_clear_explicit(&g_lock, memory_order_release); }

void ray_qsbr_enable(int slots) {
    if (atomic_load(&g_on)) return;
    if (slots < 1) slots = 1;
    g_active = (_Atomic(uint64_t)*)ray_sys_alloc((size_t)slots * sizeof(*g_active));
    if (!g_active) return;
    for (int i = 0; i < slots; i++) atomic_init(&g_active[i], 0);
    g_cap = slots;
    atomic_store(&g_on, true);
}

bool ray_qsbr_on(void) { return atomic_load_explicit(&g_on, memory_order_relaxed); }

int ray_qsbr_register(void) {
    if (!ray_qsbr_on()) return -1;
    int s = atomic_fetch_add(&g_nslots, 1);
    if (s >= g_cap) { atomic_fetch_sub(&g_nslots, 1); return -1; }
    return s;
}

void ray_qsbr_begin(int slot) {
    if (slot < 0) return;
    atomic_store(&g_active[slot], atomic_fetch_add(&g_epoch, 1) + 1);
}

void ray_qsbr_end(int slot) {
    if (slot < 0) return;
    atomic_store(&g_active[slot], 0);
}

uint64_t ray_qsbr_now(void) { return atomic_load(&g_epoch); }

uint64_t ray_qsbr_min_active(void) {
    uint64_t m = UINT64_MAX;
    int n = atomic_load(&g_nslots);
    if (n > g_cap) n = g_cap;
    for (int i = 0; i < n; i++) {
        uint64_t a = atomic_load(&g_active[i]);
        if (a && a < m) m = a;
    }
    return m;
}

void ray_qsbr_retire(ray_t* v) { ray_qsbr_retire_fn(v, NULL); }

void ray_qsbr_retire_fn(ray_t* v, void (*fin)(ray_t* v)) {
    if (!v || RAY_IS_ERR(v)) return;
    uint64_t e = atomic_fetch_add(&g_epoch, 1) + 1;
    q_lock();
    if (g_n == g_ents_cap) {
        int64_t cap = g_ents_cap ? g_ents_cap * 2 : 256;
        qsbr_ent_t* n = (qsbr_ent_t*)ray_sys_realloc(g_ents, (size_t)cap * sizeof(*n));
        if (!n) {
            /* No room to defer: the object stays referenced for good rather
             * than released under a reader (a leak, never a use after free). */
            q_unlock();
            return;
        }
        g_ents = n;
        g_ents_cap = cap;
    }
    g_ents[g_n++] = (qsbr_ent_t){ v, e, fin };
    q_unlock();
}

int64_t ray_qsbr_reclaim(void) {
    int64_t total = 0;
    for (;;) {
        qsbr_ent_t batch[64];
        int nb = 0;
        uint64_t min = ray_qsbr_min_active();
        q_lock();
        int64_t keep = 0;
        for (int64_t i = 0; i < g_n; i++) {
            if (g_ents[i].epoch < min && nb < 64) batch[nb++] = g_ents[i];
            else g_ents[keep++] = g_ents[i];
        }
        g_n = keep;
        q_unlock();
        for (int i = 0; i < nb; i++) {
            if (batch[i].fin) batch[i].fin(batch[i].v);
            else ray_release(batch[i].v);
        }
        total += nb;
        if (nb < 64) return total;
    }
}

int64_t ray_qsbr_pending(void) {
    q_lock();
    int64_t n = g_n;
    q_unlock();
    return n;
}
