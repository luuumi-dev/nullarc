// SPDX-License-Identifier: MIT
// BO handle returned twice: a userspace TOCTOU between acd_bo_free()'s kernel BO_FREE
// ioctl and its bos[handle] clear, against a fake kext with PhxBringup's exact
// lowest-free-slot scan (mesa-patches-phoenix/0008). CPU only: no IOKit, no GPU, no
// Mesa checkout needed.
//
// Two builds of the same test body:
//   default             - an embedded copy of the shim's acd_bo_alloc()/acd_bo_free()
//                        table logic, compiled either in the UNPATCHED order
//                        (free-then-clear, no dup-branch free) or, with
//                        -DBO_TABLE_CLEAR_BEFORE_FREE=1, in the PATCHED order.
//   RADV_DARWIN_TEST_REAL_DRM - #include the real ac_darwin_drm.c (patched or not) and
//                        drive it through its public API instead of the model.
//
// Set BO_TABLE_EXPECT_PATCHED=1 to assert the fixed behaviour (default), 0 to assert
// the unpatched behaviour (the before-half of the proof).
#define _DARWIN_C_SOURCE /* usleep */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef RADV_DARWIN_TEST_REAL_DRM
/* The real ABI: the fake kext answers the same selector numbers the real shim sends. */
#include "ac_darwin_kext.h"
#else
#define N48N_MAX_BOS 4096u /* handles 1..4095; 0 is never valid (PHXN_MAX_BOS, PhxNativeABI.h) */
enum { ACD_SEL_BO_CREATE = 3, ACD_SEL_BO_FREE = 4 }; /* PHXN_SEL_BOCREATE / PHXN_SEL_BOFREE */
#endif

/* ------------------------------------------------------------------ checks */
static atomic_uint checks;
#define CHECK(x) do { atomic_fetch_add(&checks, 1); if (!(x)) { \
   fprintf(stderr, "check failed %d: %s\n", __LINE__, #x); abort(); } } while (0)

#ifndef BO_TABLE_EXPECT_PATCHED
#define BO_TABLE_EXPECT_PATCHED 1
#endif

/* ---------------------------------------------------- fake PhxBringup kext */
/* Mirrors src/phxbringup/PhxBringup.cpp doBoCreate/doBoFree:
 *   h = 1; while (h < PHXN_MAX_BOS && bos[h].md) h++;   -> lowest free slot, 1..4095
 *   doBoFree: boRelease(*b) -> b = Bo{}                 -> the slot is free the moment
 *                                                          the ioctl has run, under the
 *                                                          kext's own per-client lock.
 * live[] is the kext's per-client table; "live kernel BOs" = creates - frees. */
struct fake_kext {
   pthread_mutex_t lock;          /* the kext's per-client IOLock */
   bool live[N48N_MAX_BOS];
   atomic_uint creates, frees, create_calls, free_calls;
   atomic_uint last_created; /* handle the kext handed out most recently */
   /* deterministic park hook: bo_free parks HERE (slot already cleared, kext lock
      released) until the test releases it. */
   pthread_cond_t parked, go;
   pthread_mutex_t park_lock;
   atomic_uint parked_count;
   bool park_armed;
   /* stress hook: sleep this many microseconds at the same point. */
   atomic_uint delay_us;
};

static int fake_call(void *ctx, uint32_t sel, const uint64_t *sin, uint32_t nsin,
                     const void *stin, size_t stinsz, uint64_t *sout, uint32_t *nsout,
                     void *stout, size_t *stoutsz)
{
   struct fake_kext *k = ctx;
   (void)stin; (void)stout; (void)stoutsz;
   if (sel == ACD_SEL_BO_CREATE) {
      const uint32_t h_req = (uint32_t)(stinsz / 64); (void)h_req;
      atomic_fetch_add(&k->create_calls, 1);
      pthread_mutex_lock(&k->lock);
      uint32_t h = 1;
      while (h < N48N_MAX_BOS && k->live[h])
         h++;
      if (h >= N48N_MAX_BOS) {
         pthread_mutex_unlock(&k->lock);
         return 0xe00002beu; /* kIOReturnNoResources */
      }
      k->live[h] = true;
      pthread_mutex_unlock(&k->lock);
      atomic_store(&k->last_created, h);
      atomic_fetch_add(&k->creates, 1);
      sout[0] = h; sout[1] = 4096; sout[2] = 4; sout[3] = 0;
      *nsout = 4;
      return 0;
   }
   if (sel == ACD_SEL_BO_FREE) {
      CHECK(nsin == 1);
      const uint32_t h = (uint32_t)sin[0];
      atomic_fetch_add(&k->free_calls, 1);
      pthread_mutex_lock(&k->lock);
      if (h == 0 || h >= N48N_MAX_BOS || !k->live[h]) {
         pthread_mutex_unlock(&k->lock);
         return 0xe00002f0u; /* kIOReturnNotFound */
      }
      k->live[h] = false; /* the slot is free from here on */
      pthread_mutex_unlock(&k->lock);
      atomic_fetch_add(&k->frees, 1);
      /* ---- park point: slot cleared, kext lock dropped, ioctl not yet returned ---- */
      const unsigned d = atomic_load(&k->delay_us);
      if (d)
         usleep(d);
      pthread_mutex_lock(&k->park_lock);
      if (k->park_armed) {
         k->park_armed = false;
         atomic_fetch_add(&k->parked_count, 1);
         pthread_cond_broadcast(&k->parked);
         pthread_cond_wait(&k->go, &k->park_lock); /* released by the test */
      }
      pthread_mutex_unlock(&k->park_lock);
      return 0;
   }
   CHECK(false && "unexpected selector");
   return 0xe00002c2u;
}

static void fake_init(struct fake_kext *k)
{
   pthread_mutex_init(&k->lock, NULL);
   pthread_mutex_init(&k->park_lock, NULL);
   pthread_cond_init(&k->parked, NULL);
   pthread_cond_init(&k->go, NULL);
   atomic_init(&k->creates, 0); atomic_init(&k->frees, 0);
   atomic_init(&k->create_calls, 0); atomic_init(&k->free_calls, 0);
   atomic_init(&k->parked_count, 0); atomic_init(&k->delay_us, 0);
   atomic_init(&k->last_created, 0);
   k->park_armed = false;
}

static long fake_live(const struct fake_kext *k)
{
   return (long)atomic_load(&k->creates) - (long)atomic_load(&k->frees);
}

static void fake_arm_park(struct fake_kext *k)
{
   pthread_mutex_lock(&k->park_lock);
   k->park_armed = true;
   pthread_mutex_unlock(&k->park_lock);
}

static void fake_wait_parked(struct fake_kext *k)
{
   pthread_mutex_lock(&k->park_lock);
   while (!atomic_load(&k->parked_count))
      pthread_cond_wait(&k->parked, &k->park_lock);
   pthread_mutex_unlock(&k->park_lock);
}

static void fake_release(struct fake_kext *k)
{
   pthread_mutex_lock(&k->park_lock);
   pthread_cond_broadcast(&k->go);
   pthread_mutex_unlock(&k->park_lock);
}

/* ------------------------------------------------------------ the shim API */
#ifdef RADV_DARWIN_TEST_REAL_DRM
/* The real thing, compiled from the Mesa checkout: same kext ops indirection. */
#include "ac_darwin_drm.c"
/* IOKit is never opened here: acd_bo_alloc()/acd_bo_free() go through core->kext, which
 * the test builds from acd_kext_create() with the fake ops. These three are the only
 * unresolved externs of the closure. */
int acd_kext_open_iokit(struct acd_kext **out) { (void)out; return -ENOSYS; }
int acd_kext_open_exact_iokit(struct acd_kext **out) { (void)out; return -ENOSYS; }
int acd_kext_adopt_exact_iokit(mach_port_t *conn, struct acd_kext **out) { (void)conn; (void)out; return -ENOSYS; }
static struct acd_core *g_core_test;
static struct acd_device *dev;

static int shim_init(struct fake_kext *k)
{
   struct acd_kext_ops ops = {.call = fake_call};
   g_core_test = calloc(1, sizeof *g_core_test);
   CHECK(g_core_test);
   pthread_mutex_init(&g_core_test->bo_lock, NULL);
   g_core_test->kext = acd_kext_create(&ops, k);
   CHECK(g_core_test->kext);
   dev = calloc(1, sizeof *dev);
   CHECK(dev);
   dev->core = g_core_test;
   dev->canned = acd_canned_device();
   /* acd_bo_alloc()/acd_bo_free() touch only core->kext, core->bos and core->bo_lock. */
   return 0;
}
static int shim_alloc(size_t size, void **out_bo, uint32_t *out_h)
{
   struct amdgpu_bo_alloc_request req = {.alloc_size = size, .phys_alignment = 4096,
                                         .preferred_heap = 4 /* VRAM */, .flags = 0};
   amdgpu_bo_handle b = NULL;
   const int r = acd_bo_alloc(dev, &req, &b);
   *out_bo = b; *out_h = b ? b->handle : 0;
   return r;
}
static int shim_free(void *bo)
{
   return acd_bo_free(dev, (amdgpu_bo_handle)bo);
}
static void *shim_table(uint32_t h) { return dev->core->bos[h]; }
static void shim_table_set(uint32_t h, void *v) { dev->core->bos[h] = v; }
static pthread_mutex_t *shim_bo_lock(void) { return &dev->core->bo_lock; }
#else /* self-contained model of ac_darwin_drm.c's table logic */
struct model_bo {
   uint32_t handle;
   uint64_t size;
};
struct model_core {
   pthread_mutex_t bo_lock;
   struct model_bo *bos[N48N_MAX_BOS];
};
static struct model_core core;
static struct fake_kext *fk;

#ifndef BO_TABLE_CLEAR_BEFORE_FREE
#define BO_TABLE_CLEAR_BEFORE_FREE BO_TABLE_EXPECT_PATCHED
#endif
#ifndef BO_TABLE_DUP_BRANCH_FREE
#define BO_TABLE_DUP_BRANCH_FREE BO_TABLE_EXPECT_PATCHED
#endif

/* acd_kr_to_errno() (ac_darwin_kext.c): NoMemory/NoResources -> -ENOMEM, NotFound -> -ENOENT */
static int model_kr_to_errno(int kr)
{
   const uint32_t k = (uint32_t)kr;
   if (!k) return 0;
   if (k == 0xe00002bdu || k == 0xe00002beu) return -ENOMEM;
   if (k == 0xe00002f0u) return -ENOENT;
   return -EIO;
}
static int model_kext_bo_create(struct fake_kext *k, uint32_t *handle)
{
   uint64_t sout[4] = {0}; uint32_t nout = 4;
   const int kr = fake_call(k, ACD_SEL_BO_CREATE, NULL, 0, NULL, 64, sout, &nout, NULL, NULL);
   if (kr) return model_kr_to_errno(kr);
   *handle = (uint32_t)sout[0];
   return 0;
}
static int model_kext_bo_free(struct fake_kext *k, uint32_t h)
{
   const uint64_t sin[1] = {h};
   return model_kr_to_errno(fake_call(k, ACD_SEL_BO_FREE, sin, 1, NULL, 0, NULL, NULL, NULL, NULL));
}

static int shim_init(struct fake_kext *k)
{
   fk = k;
   pthread_mutex_init(&core.bo_lock, NULL);
   return 0;
}

/* acd_bo_alloc() (ac_darwin_drm.c:932-980) */
static int shim_alloc(size_t size, void **out_bo, uint32_t *out_h)
{
   struct model_bo *b = calloc(1, sizeof *b);
   CHECK(b);
   uint32_t c_handle;
   const int r = model_kext_bo_create(fk, &c_handle);
   if (r) { free(b); *out_bo = NULL; *out_h = 0; return r; }
   b->handle = c_handle; b->size = size;
   pthread_mutex_lock(&core.bo_lock);
   const bool dup = core.bos[c_handle] != NULL;
   if (!dup)
      core.bos[c_handle] = b;
   pthread_mutex_unlock(&core.bo_lock);
   if (dup) {
      fprintf(stderr, "radv-darwin: kext returned BO handle %u twice\n", c_handle);
#if BO_TABLE_DUP_BRANCH_FREE
      (void)model_kext_bo_free(fk, c_handle);
#endif
      free(b);
      *out_bo = NULL; *out_h = c_handle;
      return -EIO;
   }
   *out_bo = b; *out_h = c_handle;
   return 0;
}

/* acd_bo_free() (ac_darwin_drm.c:1002-1022) */
static int shim_free(void *bo)
{
   struct model_bo *b = bo;
   CHECK(b && b->handle);
#if BO_TABLE_CLEAR_BEFORE_FREE
   /* patched: clear under bo_lock, with the bound, BEFORE the kernel free */
   pthread_mutex_lock(&core.bo_lock);
   if (b->handle < N48N_MAX_BOS && core.bos[b->handle] == b)
      core.bos[b->handle] = NULL;
   pthread_mutex_unlock(&core.bo_lock);
   const int r2 = model_kext_bo_free(fk, b->handle);
#else
   /* unpatched: kernel free first, clear after */
   const int r2 = model_kext_bo_free(fk, b->handle);
   pthread_mutex_lock(&core.bo_lock);
   if (core.bos[b->handle] == b)
      core.bos[b->handle] = NULL;
   pthread_mutex_unlock(&core.bo_lock);
#endif
   free(b);
   return r2;
}
static void *shim_table(uint32_t h) { return core.bos[h]; }
static void shim_table_set(uint32_t h, void *v) { core.bos[h] = v; }
static pthread_mutex_t *shim_bo_lock(void) { return &core.bo_lock; }
#endif /* RADV_DARWIN_TEST_REAL_DRM */

/* --------------------------------------------------------------- test body */
static struct fake_kext K;

/* T1 frees h and parks inside the kernel's BO_FREE (slot cleared, not yet returned);
 * T2 allocates and receives the same h from the kext. */
struct t1_arg { void *bo; int r; };
static void *t1_free(void *p)
{
   struct t1_arg *a = p;
   a->r = shim_free(a->bo);
   return NULL;
}

static int test1_deterministic(void)
{
   const long before = fake_live(&K);
   void *bo; uint32_t h;
   CHECK(shim_alloc(4096, &bo, &h) == 0 && bo);
   CHECK(shim_table(h) == bo);
   /* pre-fill lower slots so the recycled handle is a specific, predictable one */
   for (uint32_t i = 1; i < h; i++)
      CHECK(K.live[i]);

   fake_arm_park(&K);
   pthread_t t1; struct t1_arg a = {.bo = bo, .r = 99};
   CHECK(pthread_create(&t1, NULL, t1_free, &a) == 0);
   fake_wait_parked(&K);          /* T1 is parked: kext slot h is FREE, shim entry still set? */
   const bool stale_entry_visible = shim_table(h) != NULL;

   void *bo2; uint32_t h2;
   const int r2 = shim_alloc(4096, &bo2, &h2);
   const bool dup_msg = (r2 == -EIO);
   const bool got_same = (h2 == h) || (r2 != 0 && atomic_load(&K.last_created) == h);
   fake_release(&K);              /* let T1 finish its clear */
   CHECK(pthread_join(t1, NULL) == 0);
   CHECK(a.r == 0);
   const long after_t1 = fake_live(&K);

   if (BO_TABLE_EXPECT_PATCHED) {
      CHECK(!stale_entry_visible);  /* entry cleared before the ioctl */
      CHECK(got_same && r2 == 0 && bo2 && shim_table(h) == bo2);
      CHECK(after_t1 == before + 1); /* only bo2 remains; nothing leaked */
      CHECK(shim_free(bo2) == 0 && fake_live(&K) == before);
      printf("PASS test1 patched:    handle %u recycled, dup=0, r=0, leak=0\n", h);
   } else {
      CHECK(stale_entry_visible);   /* the window is exactly here */
      CHECK(got_same && dup_msg && bo2 == NULL);
      CHECK(after_t1 == before + 1); /* the kext's new BO for h is orphaned: +1 leak */
      printf("PASS test1 unpatched:  handle %u recycled, dup=1, r=-EIO, kernel leak=+1\n", h);
      /* clean the orphan the unpatched path leaked so later tests start clean */
      pthread_mutex_lock(&K.lock); K.live[h] = false; pthread_mutex_unlock(&K.lock);
      atomic_fetch_add(&K.frees, 1);
      CHECK(fake_live(&K) == before);
   }
   return 0;
}

/* Deliberately leave a stale entry in the table while the kext hands out that slot:
 * the dup branch must return -EIO and must release the kernel BO it just made. */
static int test2_dup_branch_leak_guard(void)
{
   const long before = fake_live(&K);
   /* allocate two, free the lower one so the kext recycles its slot, then restore the
    * stale entry by hand (what the race leaves behind). */
   void *lo, *hi; uint32_t hlo, hhi;
   CHECK(shim_alloc(4096, &lo, &hlo) == 0);
   CHECK(shim_alloc(4096, &hi, &hhi) == 0 && hhi > hlo);
   CHECK(shim_free(lo) == 0);
   pthread_mutex_lock(shim_bo_lock());
   CHECK(shim_table(hlo) == NULL);
   shim_table_set(hlo, hi); /* stale: the table claims slot hlo is the BO at hhi */
   pthread_mutex_unlock(shim_bo_lock());

   void *b; uint32_t h;
   const int r = shim_alloc(4096, &b, &h);
   if (h == 0) h = atomic_load(&K.last_created);
   CHECK(h == hlo);
   pthread_mutex_lock(shim_bo_lock());
   shim_table_set(hlo, NULL); /* drop the planted entry */
   pthread_mutex_unlock(shim_bo_lock());
   CHECK(r == -EIO && b == NULL);
   const long leak = fake_live(&K) - (before + 1); /* +1 for hi, which is still live */
   if (BO_TABLE_EXPECT_PATCHED) {
      CHECK(leak == 0);
      printf("PASS test2 patched:    dup -> -EIO and kernel BO released, leak=0\n");
   } else {
      CHECK(leak == 1);
      printf("PASS test2 unpatched:  dup -> -EIO, kernel BO orphaned, leak=+1\n");
      pthread_mutex_lock(&K.lock); K.live[hlo] = false; pthread_mutex_unlock(&K.lock);
      atomic_fetch_add(&K.frees, 1);
   }
   CHECK(shim_free(hi) == 0 && fake_live(&K) == before);
   return 0;
}

/* 8 threads x ITERS alloc/free pairs on one shared table, RUNS times. */
#define NTHREADS 8
#define ITERS 2000
#define RUNS 20
static atomic_uint dup_seen, eio_seen, free_fail, nomem_seen;
static void *stress(void *p)
{
   const unsigned seed = (unsigned)(uintptr_t)p;
   for (int i = 0; i < ITERS; i++) {
      void *b; uint32_t h;
      const int r = shim_alloc(4096, &b, &h);
      if (r == -EIO) { atomic_fetch_add(&dup_seen, 1); atomic_fetch_add(&eio_seen, 1); continue; }
      if (r == -ENOMEM) {
         /* unpatched only: leaked kernel BOs have filled the 4095-slot table */
         atomic_fetch_add(&nomem_seen, 1);
         CHECK(!BO_TABLE_EXPECT_PATCHED);
         continue;
      }
      CHECK(r == 0 && b);
      /* keep a few alive briefly so slots churn below the high water mark */
      if ((i + seed) % 7 == 0) {
         void *c; uint32_t hc;
         if (shim_alloc(4096, &c, &hc) == 0) CHECK(shim_free(c) == 0);
      }
      if (shim_free(b) != 0) atomic_fetch_add(&free_fail, 1);
   }
   return NULL;
}

static int test3_stress(void)
{
   atomic_store(&dup_seen, 0); atomic_store(&eio_seen, 0); atomic_store(&free_fail, 0);
   atomic_store(&nomem_seen, 0);
   const unsigned delay = getenv("BO_DUP_DELAY_US") ? (unsigned)atoi(getenv("BO_DUP_DELAY_US")) : 50;
   atomic_store(&K.delay_us, delay);
   const long before = fake_live(&K);
   for (int run = 0; run < RUNS; run++) {
      pthread_t t[NTHREADS];
      for (unsigned i = 0; i < NTHREADS; i++)
         CHECK(pthread_create(&t[i], NULL, stress, (void *)(uintptr_t)(i + 1)) == 0);
      for (unsigned i = 0; i < NTHREADS; i++)
         CHECK(pthread_join(t[i], NULL) == 0);
      /* the shim's table must be empty again; patched: the kext's too (no leak).
       * unpatched: every dup left one kernel BO behind, so live == before + dups. */
      pthread_mutex_lock(shim_bo_lock());
      for (uint32_t h = 1; h < N48N_MAX_BOS; h++)
         CHECK(shim_table(h) == NULL);
      pthread_mutex_unlock(shim_bo_lock());
      if (BO_TABLE_EXPECT_PATCHED)
         CHECK(fake_live(&K) == before);
      else
         /* every dup orphaned one kernel BO; once 4095 are orphaned the kext table is
          * full and further allocations answer -ENOMEM instead (that is the leak's
          * long-run consequence, which the patched order never reaches). */
      CHECK(fake_live(&K) == before + (long)atomic_load(&dup_seen) ||
            (fake_live(&K) == (long)(N48N_MAX_BOS - 1) && atomic_load(&nomem_seen) > 0));
   }
   atomic_store(&K.delay_us, 0);
   const unsigned d = atomic_load(&dup_seen), e = atomic_load(&eio_seen), f = atomic_load(&free_fail);
   const unsigned n = atomic_load(&nomem_seen);
   printf("stress: %u threads x %u iters x %u runs (delay %u us): dup=%u -EIO=%u -ENOMEM=%u free-fail=%u live=%ld\n",
          NTHREADS, ITERS, RUNS, delay, d, e, n, f, fake_live(&K));
   if (BO_TABLE_EXPECT_PATCHED) {
      CHECK(d == 0 && e == 0 && n == 0 && f == 0 && fake_live(&K) == before);
      printf("PASS test3 patched:    0 dup, 0 -EIO, 0 leaks, final live kernel BOs == 0\n");
   } else {
      /* the unpatched order is a race, not a certainty: prove it is reachable, that every
       * hit is an -EIO, and that each hit leaked exactly one kernel BO (live == dups). */
      CHECK(d >= 1 && e == d && f == 0);
      CHECK(fake_live(&K) == before + (long)d ||
            (fake_live(&K) == (long)(N48N_MAX_BOS - 1) && n > 0));
      printf("PASS test3 unpatched:  race reached %u times, each -EIO, each +1 kernel leak "
             "(%d kernel BOs orphaned, table %s)\n", d, (int)d, n ? "filled -> -ENOMEM" : "not yet full");
   }
   return 0;
}

int main(void)
{
   setvbuf(stdout, NULL, _IOLBF, 0);
   fake_init(&K);
   CHECK(shim_init(&K) == 0);
   const char *mode =
#ifdef RADV_DARWIN_TEST_REAL_DRM
      "real ac_darwin_drm.c"
#else
      "model"
#endif
      ;
#ifdef RADV_DARWIN_TEST_REAL_DRM
   /* the real file's order is fixed by its source; the test asserts which one it is */
   const char *order = BO_TABLE_EXPECT_PATCHED ? "clear-then-free (0008 applied)" : "free-then-clear (pre-0008)";
#else
   const char *order = BO_TABLE_CLEAR_BEFORE_FREE ? "clear-then-free" : "free-then-clear";
#endif
   printf("radv-darwin BO handle dup: %s, table order %s, %s\n", mode, order,
          BO_TABLE_EXPECT_PATCHED ? "expecting patched behaviour" : "expecting unpatched behaviour");
   CHECK(test1_deterministic() == 0);
   CHECK(test2_dup_branch_leak_guard() == 0);
   CHECK(test3_stress() == 0);
   if (BO_TABLE_EXPECT_PATCHED)
      CHECK(fake_live(&K) == 0); /* unpatched: the orphans are the leak being proven */
#ifdef RADV_DARWIN_TEST_REAL_DRM
   free(dev);
   acd_kext_destroy(g_core_test->kext);
   pthread_mutex_destroy(&g_core_test->bo_lock);
   free(g_core_test);
#endif
   printf("PASS %s (%u checks): BO handle %s, GPU_executed=false\n", mode, atomic_load(&checks),
          BO_TABLE_EXPECT_PATCHED ? "never returned twice; 0 kernel BO leaks" : "TOCTOU reproduced");
   return 0;
}
