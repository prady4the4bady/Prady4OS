/* kernel/syscall/sys_surface.c — per-client surfaces (Layer 7, DDR-706).
 *
 * A surface is a kernel-owned, physically-contiguous PMM buffer (BGRA) that the
 * kernel maps into both the client (to draw) and the compositor (to read) — the
 * same shared-physical model as SYS_FB_MAP, so the compositor composites straight
 * from the client's pixels with no copy. Bounded table of 16 surfaces.
 */
#include "cred.h"
#include "mac.h"          /* DDR-1225 P6a */
#include "aether.h"       /* DDR-1254: the audit log */
#include "syscall.h"
#include "sched.h"
#include "mm.h"           /* DDR-1181 */
#include "rgroup.h"       /* DDR-1225 §13.3: who pays for the buffer */
#include "uaccess.h"
#include "errno.h"
#include "vmm.h"
#include "pmm.h"
#include "spinlock.h"

#define SURFACE_MAX        16
/* DDR-1007: three limits, and they are ONE quantity wearing three hats. Before
 * this, only the first was written down and the second merely happened to agree
 * with it:
 *
 *   - SURFACE_DIM_MAX bounds each axis.
 *   - SURFACE_BYTES_MAX bounds w*h*4, which is what actually has to fit.
 *   - SURFACE_VA_SLOT is the per-id window in the owner's (and the
 *     compositor's) address space.
 *
 * sys_surface_map maps s->npages pages starting at BASE + id*SLOT and does NOT
 * check that npages fits the slot. So raising DIM_MAX without raising SLOT maps
 * surface N's buffer across surface N+1's window -- in the compositor, which
 * maps surfaces belonging to OTHER processes. That is a cross-window leak, not a
 * rendering artefact. The _Static_asserts below exist so the next raise is a
 * build error rather than that. (§INV.13's PT_HI lesson: one quantity, two
 * definitions, one of them undocumented.) */
#define SURFACE_DIM_MAX    1024u               /* >= the 1024x768 scanout       */
#define SURFACE_BYTES_MAX  (4u * 1024u * 1024u) /* one buddy order-10 block     */
#define SURFACE_VA_BASE    0x8600000000ull     /* below the FB mapping (0x8700000000) */
/* DDR-1189 A2 P2-1: no ELF image reaches the surface window. */
_Static_assert(SURFACE_VA_BASE >= USER_IMAGE_TOP, "surfaces sit above every ELF image");
#define SURFACE_VA_SLOT    0x400000ull         /* 4 MiB per surface id          */

_Static_assert(SURFACE_BYTES_MAX <= SURFACE_VA_SLOT,
               "a surface buffer must fit its per-id VA window, or map() runs "
               "surface N's pages over surface N+1's (DDR-1007 §1)");
_Static_assert((uint64_t)SURFACE_DIM_MAX * SURFACE_DIM_MAX * 4u <= SURFACE_BYTES_MAX,
               "the worst-case square surface must fit SURFACE_BYTES_MAX, or "
               "order_for's silent clamp at o<10 under-allocates (DDR-1007 §2.1)");
_Static_assert(SURFACE_VA_BASE + (uint64_t)SURFACE_MAX * SURFACE_VA_SLOT
                   <= 0x8700000000ull,
               "the surface VA region must stay below the framebuffer mapping");

/* DDR-729: a client/compositor mapping is a VIEW of surface-layer-owned frames.
 * PTE_SW_SHARED makes free_subtree (vmm_destroy_address_space) skip these leaves
 * exactly like the vDSO, so address-space teardown never frees surface frames —
 * the surface layer is the sole owner and surface_free_slot the sole free point. */
#define SURF_VIEW_FLAGS    (VMM_USER | VMM_RW | VMM_NX | PTE_SW_SHARED)

#define SURFACE_KQ 32                          /* per-surface key ring (DDR-708) */
#define SURFACE_EQ 8                           /* per-surface event ring (DDR-718) */
/* Event types, ALL of them — this comment used to name only type 1, which is
 * how a duplicate number gets shipped (DDR-998 §2):
 *   1 = RESIZE_REQ(w,h)   DDR-718
 *   2 = SCROLL(delta)     DDR-725
 *   3 = COMPOSITED        DDR-911
 *   4 = CLOSE             DDR-998 — "save your state, you are about to go" */
struct surf_event { uint16_t type, arg0, arg1; };
struct surface {
    uint64_t phys;
    uint32_t w, h, npages;
    uint32_t owner_pid;
    int32_t  x, y, z;                           /* z = stacking order (DDR-708) */
    uint8_t  used, committed, focused;
    uint8_t  kq[SURFACE_KQ];                    /* forwarded keystrokes (focused window) */
    uint8_t  kq_head, kq_tail;
    char     title[16];                         /* window title, NUL-terminated (DDR-715) */
    struct surf_event eq[SURFACE_EQ];           /* compositor->owner events (DDR-718) */
    uint8_t  eq_head, eq_tail;
    /* DDR-998: bumped on every allocation of this slot. An id does NOT identify
     * a surface — 16 slots are recycled immediately by surf_take_free, so a
     * deferred action holding only an id can land on a different process's
     * window that merely inherited the number. Holders pair (id, gen). */
    uint32_t gen;
    struct rgroup *grp;                         /* charged for the buffer; NULL = nobody */
};
static struct surface g_surf[SURFACE_MAX];
static int32_t g_z_top;                         /* monotonic stacking counter */
static spinlock_t g_surf_lock = SPINLOCK_INIT;  /* DDR-729: guards g_surf slot lifecycle */

/* DDR-998: `gen` APPENDED. This struct is declared TWICE — here and at
 * user/compositor.c:43 — and sys_surface_poll copies out
 * count * sizeof(struct surface_info) into the caller's array, so a size
 * disagreement silently overruns the compositor's stack buffer. Both
 * declarations must change in the SAME commit (§INV.13's PT_HI lesson). */
struct surface_info { uint32_t id, w, h; int32_t x, y, z; uint32_t focused; char title[16];
                      uint32_t gen; };

/* DDR-1254 P2: what an agent gets of a window. user/agentui.c and
 * user/agent_base.c have a copy. */
struct ui_window { uint32_t id, gen; int32_t x, y, z; uint32_t w, h, focused; char title[16]; };
struct ui_text { uint32_t window, gen; char text[32]; };     /* ACTION_UI_INPUT's content */
#define UI_LIST   1
#define UI_TYPE   2
#define UI_ACTION 3
#define UI_GIVEN  4                 /* DDR-1258: agent and type in, the approval out */
_Static_assert(sizeof(struct ui_window) == 48, "SYS_UI's record is an ABI");
int uiread_ok(struct tcb *t);                   /* sys_aether.c */

/* DDR-1007: the `o < 10` clamp is a SILENT under-allocation if npages > 1024 --
 * the caller would get 4 MiB for a larger request. It is left as-is rather than
 * given an error path (the two free paths pass an already-validated onpages, so
 * a signature change buys nothing), and instead made unreachable by the
 * SURFACE_BYTES_MAX assertion above. Do not raise SURFACE_DIM_MAX without it. */
static unsigned order_for(uint64_t npages) {
    unsigned o = 0;
    while (((uint64_t)1 << o) < npages && o < 10) o++;
    return o;
}

/* DDR-1225 §13.3: what a buffer of this order costs its group. */
static uint64_t win_pages(unsigned order) {
    return ((uint64_t)1 << order) + RG_WIN_PAGES;
}

/* DDR-729 — the ONE free point. Under g_surf_lock, capture the slot's frames and
 * clear it (used=0); the caller returns the frames to the buddy allocator OUTSIDE
 * the lock (pmm_free is not held under IRQ-off), and then the charge. Returns 0
 * if the slot was live (caller must free *phys at *order), 1 if it was already
 * empty (nothing to do). */
static int surf_take_free(struct surface *s, uint64_t *phys, unsigned *order,
                          struct rgroup **grp) {
    if (!s->used)
        return 1;
    *phys  = s->phys;
    *order = order_for(s->npages);
    *grp   = s->grp;
    /* DDR-998: this wipe is whole-struct, so it would take `gen` with it and
     * every tenancy would come back as gen 1 — a generation counter that
     * counts to one is not a generation counter. Save and restore it across
     * the clear. Found by reading the FREE path after writing the bump in the
     * ALLOC path; the bump alone looks correct in isolation. */
    uint32_t keep_gen = s->gen;
    for (unsigned i = 0; i < sizeof *s; i++) ((uint8_t *)s)[i] = 0;   /* clears used */
    s->gen = keep_gen;
    return 0;
}

static long sys_surface_create(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    uint32_t w = (uint32_t)a1, h = (uint32_t)a2;
    if (w == 0 || h == 0 || w > SURFACE_DIM_MAX || h > SURFACE_DIM_MAX)
        return -EINVAL;
    if ((uint64_t)w * h * 4 > SURFACE_BYTES_MAX)   /* DDR-1007: the real bound */
        return -EINVAL;
    if (!mac_may(MAC_WINDOW))                      /* DDR-1225 §14.3; K21: 0 && */
        return -EPERM;
    /* Allocate + zero the buffer BEFORE the lock (a memset of up to 1 MiB must
     * not run under the IRQ-off slot lock). */
    uint64_t bytes = (uint64_t)w * h * 4;
    uint64_t npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    unsigned order = order_for(npages);
    struct rgroup *grp;
    if (rg_mem_take(&grp, win_pages(order)) < 0)                 /* B12 */
        return -ENOMEM;
    uint64_t phys = pmm_alloc_pages(order);
    if (!phys) {
        rg_mem_give(&grp, win_pages(order));
        return -ENOMEM;
    }
    for (uint64_t i = 0; i < npages * PAGE_SIZE; i++)   /* zero (identity-mapped) */
        ((volatile uint8_t *)(uintptr_t)phys)[i] = 0;

    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    int id = -1;
    for (int i = 0; i < SURFACE_MAX; i++) if (!g_surf[i].used) { id = i; break; }
    if (id < 0) {
        spin_unlock_irqrestore(&g_surf_lock, fl);
        pmm_free_pages(phys, order);                   /* table full: return frames */
        rg_mem_give(&grp, win_pages(order));
        return -EMFILE;
    }
    struct surface *s = &g_surf[id];
    /* DDR-998: bump BEFORE anything else in this slot becomes visible. `gen` is
     * the only field deliberately NOT reset here — it must survive the slot's
     * reuse, since its whole job is to tell one tenancy from the next. */
    s->gen++;
    s->phys = phys; s->w = w; s->h = h; s->npages = (uint32_t)npages;
    s->grp = grp;
    s->owner_pid = current_thread->tgid; s->x = s->y = 0;
    s->z = ++g_z_top; s->focused = 0;
    s->kq_head = s->kq_tail = 0;
    s->eq_head = s->eq_tail = 0;                /* empty event ring (DDR-718) */
    s->title[0] = 0;                            /* untitled until SET_TITLE (DDR-715) */
    s->used = 1; s->committed = 0;
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return id;
}

static long sys_surface_map_locked(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    if (!s->used) { spin_unlock_irqrestore(&g_surf_lock, fl); return -EINVAL; }
    if (s->owner_pid != current_thread->tgid) {  /* a client maps only its own surface */
        spin_unlock_irqrestore(&g_surf_lock, fl);
        return -EPERM;
    }
    uint64_t phys = s->phys; uint32_t npages = s->npages;
    spin_unlock_irqrestore(&g_surf_lock, fl);   /* map on locals, not under the lock */
    uint64_t va = SURFACE_VA_BASE + (uint64_t)id * SURFACE_VA_SLOT;
    for (uint32_t i = 0; i < npages; i++)
        if (vmm_map_in(current_thread->cr3, va + (uint64_t)i * PAGE_SIZE,
                       phys + (uint64_t)i * PAGE_SIZE, SURF_VIEW_FLAGS) != 0)
            return -ENOMEM;
    return (long)va;
}

/* The compositor maps a client's surface to read it; owner check is skipped (the
 * compositor reads pixels it will composite, never gaining the owner's authority).
 * Distinguished from sys_surface_map by being the compositor path — same VA. */
static long sys_surface_map_ro(int id) {
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    if (!s->used) { spin_unlock_irqrestore(&g_surf_lock, fl); return -EINVAL; }
    uint64_t phys = s->phys; uint32_t npages = s->npages;
    spin_unlock_irqrestore(&g_surf_lock, fl);
    uint64_t va = SURFACE_VA_BASE + (uint64_t)id * SURFACE_VA_SLOT;
    for (uint32_t i = 0; i < npages; i++)
        if (vmm_map_in(current_thread->cr3, va + (uint64_t)i * PAGE_SIZE,
                       phys + (uint64_t)i * PAGE_SIZE, SURF_VIEW_FLAGS) != 0)
            return -ENOMEM;
    return (long)va;
}

/* x == SURF_POS_KEEP (INT32_MAX) keeps the current position (DDR-719): the
 * compositor owns placement (drag/maximize moves), so a client re-commit after
 * an event-channel resize must not stomp it. */
#define SURF_POS_KEEP 0x7FFFFFFF
static long sys_surface_commit(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r = 0;
    if (!s->used)                                  r = -EINVAL;
    else if (s->owner_pid != current_thread->tgid)  r = -EPERM;
    else {
        if ((int32_t)a2 != SURF_POS_KEEP) {
            s->x = (int32_t)a2;
            s->y = (int32_t)a3;
        }
        s->committed = 1;
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return r;
}

/* (id<0) -> POLL: list committed surfaces; (id>=0) -> compositor read-map.
 * One handler multiplexes so the compositor can map a surface it just polled.
 * a1 = buf/-(id+1)... kept as two distinct entry points below for clarity. */
/* The windows that are shown, back to front; every one or the caller's own. */
static int surf_list(struct surface_info buf[SURFACE_MAX], int max, int all) {
    int n = 0;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);   /* consistent snapshot */
    for (int i = 0; i < SURFACE_MAX && n < max; i++) {
        if (g_surf[i].used && g_surf[i].committed &&
            (all || g_surf[i].owner_pid == current_thread->tgid)) {
            buf[n].id = (uint32_t)i; buf[n].w = g_surf[i].w; buf[n].h = g_surf[i].h;
            buf[n].x = g_surf[i].x;  buf[n].y = g_surf[i].y;
            buf[n].z = g_surf[i].z;  buf[n].focused = g_surf[i].focused;
            buf[n].gen = g_surf[i].gen;                      /* DDR-998 */
            for (int c = 0; c < 16; c++) buf[n].title[c] = g_surf[i].title[c];
            n++;
        }
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);        /* copyout never under the lock */
    for (int i = 1; i < n; i++) {                /* insertion sort by z ascending */
        struct surface_info t = buf[i];
        int j = i - 1;
        while (j >= 0 && buf[j].z > t.z) { buf[j + 1] = buf[j]; j--; }
        buf[j + 1] = t;
    }
    return n;
}

static long sys_surface_poll(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    int max = (int)a2;
    if (max <= 0) return 0;
    if (max > SURFACE_MAX) max = SURFACE_MAX;
    struct surface_info buf[SURFACE_MAX];
    struct cred me;
    cred_snap(current_thread->cred, &me);
    /* DDR-1254 P1: root sees every window, others their own. AR3: 1; AR4: 0 */
    int all = me.euid == 0 && !sched_of_agent(current_thread);
    int n = surf_list(buf, max, all);
    if (n > 0 && copyout((void __user *)a1, buf, (size_t)n * sizeof buf[0]) < 0)
        return -EFAULT;
    return n;
}

/* Reposition a surface (DDR-710): owner or the compositor (CAP_SOVEREIGN). */
static long sys_surface_move(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r = 0;
    if (!s->used)                                                           r = -EINVAL;
    else if (s->owner_pid != current_thread->tgid && !current_thread->is_sovereign) r = -EPERM;
    else { s->x = (int32_t)a2; s->y = (int32_t)a3; }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return r;
}

/* Raise a surface to the top of the stack and give it keyboard focus (DDR-708). */
static long sys_surface_raise(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r = 0;
    if (!s->used)                                                           r = -EINVAL;
    else if (s->owner_pid != current_thread->tgid && !current_thread->is_sovereign) r = -EPERM;
    else {
        for (int i = 0; i < SURFACE_MAX; i++) g_surf[i].focused = 0;
        s->z = ++g_z_top;
        s->focused = 1;
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return r;
}

/* Compositor forwards a keystroke to a surface's private key ring (DDR-708). */
static long sys_surface_sendkey(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r = 0;
    if (!s->used)                                                           r = -EINVAL;
    else if (!current_thread->is_sovereign && s->owner_pid != current_thread->tgid) r = -EPERM;
    else {
        uint8_t nh = (uint8_t)((s->kq_head + 1) % SURFACE_KQ);
        if (nh != s->kq_tail) {                  /* drop on full */
            s->kq[s->kq_head] = (uint8_t)a2;
            s->kq_head = nh;
        }
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return r;
}

/* The owning client drains a key from its surface's ring (DDR-708). */
static long sys_surface_getkey(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r;
    if (!s->used)                                r = -EINVAL;
    else if (s->owner_pid != current_thread->tgid) r = -EPERM;
    else if (s->kq_head == s->kq_tail)           r = -1;    /* empty */
    else {
        r = (long)s->kq[s->kq_tail];
        s->kq_tail = (uint8_t)((s->kq_tail + 1) % SURFACE_KQ);
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return r;
}

/* Compositor-side: map a polled surface read-side into the caller; returns VA. */
static long sys_surface_cmap_locked(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    if (!cred_is_root())
        return -EPERM;                       /* DDR-1222 A4 */
    return sys_surface_map_ro((int)a1);
}

/* Close a surface (DDR-711): free its PMM buffer and the slot. Owner or the
 * compositor (CAP_SOVEREIGN). When the OWNER closes (its AS is active), the VA
 * range is unmapped first so a stale access faults -> clean user-kill rather than
 * touching freed frames (ADR-021). A sovereign closing another process's surface
 * frees the frames without unmapping the owner's tables (not the active AS) — the
 * owner must not access a sovereign-closed surface. */
static long sys_surface_close_locked(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a2; (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    if (!s->used) { spin_unlock_irqrestore(&g_surf_lock, fl); return -EINVAL; }
    if (s->owner_pid != current_thread->tgid && !current_thread->is_sovereign) {
        spin_unlock_irqrestore(&g_surf_lock, fl);
        return -EPERM;
    }
    int owner = (s->owner_pid == current_thread->tgid);
    uint32_t npages = s->npages;
    uint64_t phys; unsigned order; struct rgroup *grp;
    surf_take_free(s, &phys, &order, &grp);        /* captures + clears the slot */
    spin_unlock_irqrestore(&g_surf_lock, fl);
    /* Unmap the owner's (active) view so a stale access faults -> clean user-kill
     * (ADR-021); the frames' PTE_SW_SHARED means AS teardown won't touch them, but
     * an explicit close should still drop the live mapping. A sovereign closing
     * another process's surface can't touch that (inactive) AS — the owner must
     * not access a sovereign-closed surface (its poll de-lists it). */
    if (owner) {
        uint64_t va = SURFACE_VA_BASE + (uint64_t)id * SURFACE_VA_SLOT;
        /* DDR-1177: shoot down other CPUs running this AS before the free. */
        vmm_unmap_range_flush(current_thread->cr3, va, npages, 0);
    }
    pmm_free_pages(phys, order);                   /* the ONE free, outside the lock */
    rg_mem_give(&grp, win_pages(order));
    return 0;
}

/* DDR-729 — automatic reclamation: free every surface owned by an exiting pid.
 * Called from sched_exit. The owner's address space is being destroyed and no
 * thread will run in it again, so no unmap is needed; PTE_SW_SHARED guarantees
 * the subsequent vmm_destroy_address_space leaves these frames alone (no double
 * free). Frames go back to the buddy allocator OUTSIDE the lock. */
void surface_reap_pid(uint32_t pid) {
    for (int id = 0; id < SURFACE_MAX; id++) {
        uint64_t fl = spin_lock_irqsave(&g_surf_lock);
        struct surface *s = &g_surf[id];
        uint64_t phys = 0; unsigned order = 0; struct rgroup *grp = 0;
        int live = (s->used && s->owner_pid == pid)
                 ? (surf_take_free(s, &phys, &order, &grp), 1) : 0;
        spin_unlock_irqrestore(&g_surf_lock, fl);
        if (live) {
            pmm_free_pages(phys, order);
            rg_mem_give(&grp, win_pages(order));
        }
    }
}

/* Resize a surface (DDR-711): swap in a fresh zeroed buffer of the new size,
 * keeping position/stack/focus/committed. Owner-only (it owns the draw buffer).
 * The owner re-maps (SYS_SURFACE_MAP) to draw into the new buffer. */
static long sys_surface_resize_locked(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    int id = (int)a1;
    uint32_t w = (uint32_t)a2, h = (uint32_t)a3;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    if (w == 0 || h == 0 || w > SURFACE_DIM_MAX || h > SURFACE_DIM_MAX)
        return -EINVAL;
    if ((uint64_t)w * h * 4 > SURFACE_BYTES_MAX)   /* DDR-1007: the real bound */
        return -EINVAL;
    /* Allocate + zero the new buffer BEFORE the lock. */
    uint64_t bytes = (uint64_t)w * h * 4;
    uint64_t npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    unsigned norder = order_for(npages);
    struct rgroup *grp;
    if (rg_mem_take(&grp, win_pages(norder)) < 0)
        return -ENOMEM;
    uint64_t nphys = pmm_alloc_pages(norder);
    if (!nphys) {
        rg_mem_give(&grp, win_pages(norder));
        return -ENOMEM;
    }
    for (uint64_t i = 0; i < npages * PAGE_SIZE; i++)   /* zero (identity-mapped) */
        ((volatile uint8_t *)(uintptr_t)nphys)[i] = 0;

    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    if (!s->used || s->owner_pid != current_thread->tgid) {
        long r = s->used ? -EPERM : -EINVAL;
        spin_unlock_irqrestore(&g_surf_lock, fl);
        pmm_free_pages(nphys, norder);                 /* nothing to resize */
        rg_mem_give(&grp, win_pages(norder));
        return r;
    }
    uint64_t ophys = s->phys; uint32_t onpages = s->npages;
    struct rgroup *ogrp = s->grp;
    s->phys = nphys; s->w = w; s->h = h; s->npages = (uint32_t)npages;
    s->grp = grp;
    spin_unlock_irqrestore(&g_surf_lock, fl);

    uint64_t va = SURFACE_VA_BASE + (uint64_t)id * SURFACE_VA_SLOT;
    /* Drop the owner's old view; DDR-1177: shot down before the free below. */
    vmm_unmap_range_flush(current_thread->cr3, va, onpages, 0);
    pmm_free_pages(ophys, order_for(onpages));          /* free the old buffer */
    rg_mem_give(&ogrp, win_pages(order_for(onpages)));
    return 0;
}

/* Name a window (DDR-715). Owner-only; <=15 chars + NUL via copyinstr. */
static long sys_surface_set_title(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    /* Validate ownership under the lock, then copyinstr into a local (never under
     * the lock — a user-fault path must not run IRQ-off holding a spinlock); swap
     * the title in under the lock afterward. */
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r = 0;
    if (!s->used)                                r = -EINVAL;
    else if (s->owner_pid != current_thread->tgid) r = -EPERM;
    spin_unlock_irqrestore(&g_surf_lock, fl);
    if (r)
        return r;
    char title[16];
    int faulted = (copyinstr(title, (const void __user *)a2, sizeof title, 0) < 0);
    if (faulted)
        title[0] = 0;                            /* leave the window untitled */
    fl = spin_lock_irqsave(&g_surf_lock);
    if (s->used && s->owner_pid == current_thread->tgid)   /* re-check: still ours */
        for (unsigned i = 0; i < sizeof s->title; i++) s->title[i] = title[i];
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return faulted ? -EFAULT : 0;
}

/* Push a typed event to a surface's ring (DDR-718): the compositor
 * (CAP_SOVEREIGN) or the owner. a3 packs (arg0<<16)|arg1. Drop-on-full. */
static long sys_surface_sendev(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    long r = 0;
    if (!s->used)                                                           r = -EINVAL;
    else if (!current_thread->is_sovereign && s->owner_pid != current_thread->tgid) r = -EPERM;
    else {
        uint8_t nh = (uint8_t)((s->eq_head + 1) % SURFACE_EQ);
        if (nh != s->eq_tail) {
            s->eq[s->eq_head].type = (uint16_t)a2;
            s->eq[s->eq_head].arg0 = (uint16_t)((uint64_t)a3 >> 16);
            s->eq[s->eq_head].arg1 = (uint16_t)a3;
            s->eq_head = nh;
        }
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return r;
}

/* The owner drains one event (DDR-718); -EAGAIN when the ring is empty. */
static long sys_surface_getev(long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a5; (void)a6;
    (void)a3; (void)a4;
    int id = (int)a1;
    if (id < 0 || id >= SURFACE_MAX)
        return -EINVAL;
    uint64_t fl = spin_lock_irqsave(&g_surf_lock);
    struct surface *s = &g_surf[id];
    struct surf_event ev;
    long r = 0;
    if (!s->used)                                r = -EINVAL;
    else if (s->owner_pid != current_thread->tgid) r = -EPERM;
    else if (s->eq_head == s->eq_tail)           r = -EAGAIN;
    else ev = s->eq[s->eq_tail];                 /* snapshot; dequeue only if copyout ok */
    spin_unlock_irqrestore(&g_surf_lock, fl);
    if (r)
        return r;
    if (copyout((void __user *)a2, &ev, sizeof ev) < 0)
        return -EFAULT;                          /* leave the event queued */
    fl = spin_lock_irqsave(&g_surf_lock);
    if (s->used && s->owner_pid == current_thread->tgid && s->eq_head != s->eq_tail)
        s->eq_tail = (uint8_t)((s->eq_tail + 1) % SURFACE_EQ);   /* advance past the delivered event */
    spin_unlock_irqrestore(&g_surf_lock, fl);
    return 0;
}

/* DDR-1181 §3.3: the surface calls that map or unmap pages in the caller's
 * address space hold its mm lock (taken before g_surf_lock, never after). */
#define MM_LOCKED_SYSCALL(name)                                              \
    static long name(long a1, long a2, long a3, long a4, long a5, long a6) { \
        struct tcb *t = current_thread;                                      \
        mm_lock(t);                                                          \
        long rc = name##_locked(a1, a2, a3, a4, a5, a6);                     \
        mm_unlock(t);                                                        \
        return rc;                                                           \
    }
MM_LOCKED_SYSCALL(sys_surface_map)
MM_LOCKED_SYSCALL(sys_surface_cmap)
MM_LOCKED_SYSCALL(sys_surface_close)
MM_LOCKED_SYSCALL(sys_surface_resize)

/* DDR-1254 P2: an agent with CAP_UI_READ reads the state of the windows: no
 * pixels, no keys, not whose they are. */
static long ui_list(long ptr, long len) {
    if (!uiread_ok(current_thread))
        return -EPERM;
    if (!mac_may(MAC_WINDOW))
        return -EPERM;
    if (len < 0)
        return -EINVAL;
    struct surface_info s[SURFACE_MAX];
    struct ui_window w[SURFACE_MAX];
    int n = surf_list(s, SURFACE_MAX, 1);
    int fit = len / (long)sizeof w[0] < n ? (int)(len / (long)sizeof w[0]) : n;
    for (int i = 0; i < fit; i++) {
        w[i].id = s[i].id; w[i].gen = s[i].gen;
        w[i].x = s[i].x;   w[i].y = s[i].y;   w[i].z = s[i].z;
        w[i].w = s[i].w;   w[i].h = s[i].h;
        w[i].focused = s[i].focused;                             /* UR6: 0 */
        for (int c = 0; c < 16; c++) w[i].title[c] = s[i].title[c];
    }
    if (fit > 0 && copyout((void __user *)ptr, w, (size_t)fit * sizeof w[0]) < 0)
        return -EFAULT;
    aether_audit(current_thread->pid, 0, (uint64_t)n, AR_UI_READ);
    return n;
}

/* The window an action named, not one that got its number later (DDR-998). */
static struct surface *ui_window_locked(const struct ui_text *t) {
    struct surface *s = &g_surf[t->window];
    return s->used && s->committed && s->gen == t->gen ? s : 0;                 /* UT4: no gen */
}

/* DDR-1254 P3: the text comes from the approved action, never from the caller. */
static long ui_type(uint64_t action) {
    struct ui_text t;
    struct surface *s;
    uint64_t fl;
    uint32_t owner = 0, n = 0;
    long r = aether_take(current_thread->pid, action, ACTION_UI_INPUT, &t, sizeof t);
    if (r < 0)
        return r;
    for (; n < sizeof t.text && t.text[n]; n++) {
        char c = t.text[n];
        if (!((c >= ' ' && c <= '~') || c == '\n' || c == '\t' || c == '\b'))      /* UT6: 0 && */
            return -EINVAL;
    }
    if (n == 0 || n == sizeof t.text)
        return -EINVAL;
    if (t.window >= SURFACE_MAX)
        return -ENOENT;
    fl = spin_lock_irqsave(&g_surf_lock);
    if ((s = ui_window_locked(&t)))
        owner = s->owner_pid;
    spin_unlock_irqrestore(&g_surf_lock, fl);
    if (!owner)
        return -ENOENT;
    int may = mac_may(MAC_WINDOW) && sched_may_steer(owner);     /* takes other locks */
    fl = spin_lock_irqsave(&g_surf_lock);
    s = ui_window_locked(&t);
    if (!s) {
        r = -ENOENT;
    } else if (!may) {
        r = -EPERM;
    } else if (!s->focused) {                                                   /* UT5: 0 && */
        r = -EBUSY;
    } else if (n > (uint32_t)((s->kq_tail + SURFACE_KQ - 1 - s->kq_head) % SURFACE_KQ)) {
        r = -ENOSPC;                                                            /* UT7: cut n */
    } else {
        for (uint32_t i = 0; i < n; i++) {
            s->kq[s->kq_head] = (uint8_t)t.text[i];
            s->kq_head = (uint8_t)((s->kq_head + 1) % SURFACE_KQ);
        }
        r = (long)n;
    }
    spin_unlock_irqrestore(&g_surf_lock, fl);
    if (r > 0)
        aether_audit(current_thread->pid, ACTION_UI_INPUT, (uint64_t)t.window << 32 | n, AR_UI_INPUT);   /* UT12 */
    else if (r == -EPERM)
        aether_audit(current_thread->pid, 0, SYS_UI, AR_CAP_DENIED);
    return r;
}

/* DDR-1254 4.4: the operator sees what an action contains; DDR-1258: the daemon, what
 * was approved. */
static long ui_action(long op, long ptr, long len) {
    struct ui_action a;
    if (!current_thread->is_sovereign) {                                        /* UT10: 0 && */
        aether_audit(current_thread->pid, 0, SYS_UI, AR_CAP_DENIED);
        return -EPERM;
    }
    if (len != (long)sizeof a)
        return -EINVAL;
    if (copyin(&a, (const void __user *)ptr, __builtin_offsetof(struct ui_action, status)) < 0)
        return -EFAULT;
    int r = op == UI_GIVEN ? aether_given(&a) : aether_look(&a);
    if (r == 0 && copyout((void __user *)ptr, &a, sizeof a) < 0)
        return -EFAULT;
    return r;
}

static long sys_ui(long op, long ptr, long len, long a4, long a5, long a6) {
    (void)a4; (void)a5; (void)a6;
    if (op == UI_LIST)
        return ui_list(ptr, len);
    if (op == UI_TYPE)
        return ui_type((uint64_t)ptr);
    if (op == UI_ACTION || op == UI_GIVEN)
        return ui_action(op, ptr, len);
    return -EINVAL;
}

void sys_surface_register(void) {
    syscall_register(SYS_UI, sys_ui);                           /* DDR-1254 */
    syscall_register(SYS_SURFACE_CREATE, sys_surface_create);
    syscall_register(SYS_SURFACE_MAP,    sys_surface_map);
    syscall_register(SYS_SURFACE_COMMIT, sys_surface_commit);
    syscall_register(SYS_SURFACE_POLL,   sys_surface_poll);
    syscall_register(SYS_SURFACE_CMAP,   sys_surface_cmap);
    syscall_register(SYS_SURFACE_RAISE,  sys_surface_raise);    /* DDR-708 */
    syscall_register(SYS_SURFACE_SENDKEY, sys_surface_sendkey);
    syscall_register(SYS_SURFACE_GETKEY, sys_surface_getkey);
    syscall_register(SYS_SURFACE_MOVE,   sys_surface_move);     /* DDR-710 */
    syscall_register(SYS_SURFACE_CLOSE,  sys_surface_close);    /* DDR-711 */
    syscall_register(SYS_SURFACE_RESIZE, sys_surface_resize);   /* DDR-711 */
    syscall_register(SYS_SURFACE_SET_TITLE, sys_surface_set_title); /* DDR-715 */
    syscall_register(SYS_SURFACE_SENDEV, sys_surface_sendev);   /* DDR-718 */
    syscall_register(SYS_SURFACE_GETEV,  sys_surface_getev);
}
