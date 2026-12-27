// ============================================================
// vfs.c — Mectov OS Virtual File System with Directory Support
// ============================================================
// Layout pada ATA disk (konstanta di vfs.h):
//   Sector 0      : Magic signature "MECTOVFS" + metadata
//   Sector 1..256 : Node table (256 nodes × 512 bytes = 128KB)
//   Sector 257+   : File data blocks (per file, kontigu)
// ============================================================

#include "../include/vfs.h"
#include "../include/block.h"
#include "../include/utils.h"
#include "../include/mem.h"
#include "../include/ext2.h"
#include "../include/fd.h"
#include "../include/task.h"
#include "../include/spinlock.h"
#include "../include/pcache.h"
#include "../include/mount.h"
#include "../include/vmm.h"      // phys_get_stats (meminfo frame-allocator line)
#include "../include/entropy.h"   // get_random_bytes() for /dev/random

// ---- Reentrant irqsave lock (kernel locking audit v38.4) ----
//
// Protects the node table (fs_nodes[]), sector allocation, and the on-disk
// image (vfs_save/load) from concurrent syscalls on different cores. Public
// VFS functions call each other (e.g. vfs_write_file -> vfs_get_node), so the
// lock tracks owner (cpu,tid) + depth: a nested call on the same task is a
// no-op. Process context only — nothing touches VFS from an IRQ. Ordering:
// task_lock > fd_lock > vfs_lock > ata_lock.
// Reentrant and irqsave; also used by the runtime mount layer (vfs_mount.c)
// — declared in vfs.h. Public VFS functions call each other (e.g.
// vfs_write_file -> vfs_get_node), so the lock tracks owner (cpu,tid) +
// depth: a nested call on the same task is a no-op.
static spinlock_t vfs_lock = SPINLOCK_INIT;
static uint32_t vfs_eflags;
static int vfs_lock_owner = -1;
static int vfs_lock_depth = 0;

void vfs_lock_acquire(void) {
    int tid = get_current_task();
    int key = (task_get_cid() << 16) | (tid & 0xFFFF);
    if (vfs_lock_owner == key) { vfs_lock_depth++; return; }
    vfs_eflags = spin_lock_irqsave(&vfs_lock);
    vfs_lock_owner = key;
    vfs_lock_depth = 1;
}

void vfs_lock_release(void) {
    if (vfs_lock_depth > 1) { vfs_lock_depth--; return; }
    vfs_lock_depth = 0;
    vfs_lock_owner = -1;
    spin_unlock_irqrestore(&vfs_lock, vfs_eflags);
}

extern global_fd_t global_fds[MAX_GLOBAL_FDS];

// /proc generation reads these kernel-wide counters.
extern uint32_t smp_cpu_count;
extern uint32_t get_uptime_seconds(void);

extern void write_serial_string(const char*);
extern void write_serial_hex(uint32_t);

// Embedded binary for gcalc.mct
extern uint8_t _binary_gcalc_mct_start[];
extern uint8_t _binary_gcalc_mct_end[];
static uint32_t gcalc_mct_size() { return (uint32_t)(_binary_gcalc_mct_end - _binary_gcalc_mct_start); }

// Embedded binary for terminal.mct
extern uint8_t _binary_terminal_mct_start[];
extern uint8_t _binary_terminal_mct_end[];

extern uint8_t _binary_taskmgr_mct_start[];
extern uint8_t _binary_taskmgr_mct_end[];

extern uint8_t _binary_notepad_mct_start[];
extern uint8_t _binary_notepad_mct_end[];

extern uint8_t _binary_flappy_mct_start[];
extern uint8_t _binary_flappy_mct_end[];

// Embedded binary for hello.mct
extern uint8_t _binary_hello_mct_start[];
extern uint8_t _binary_hello_mct_end[];
static uint32_t hello_mct_size() { return (uint32_t)(_binary_hello_mct_end - _binary_hello_mct_start); }

// Embedded binary for keyshow.mct
extern uint8_t _binary_keyshow_mct_start[];
extern uint8_t _binary_keyshow_mct_end[];

fs_node_t fs_nodes[MAX_NODES];

// --- Internal helpers ---

static void strtolower(char* dst, const char* src) {
    while (*src) {
        char c = *src++;
        if (c >= 'A' && c <= 'Z') c += 32;
        *dst++ = c;
    }
    *dst = '\0';
}

static int copy_node_name(char* dst, const char* src) {
    int i = 0;
    if (!src || src[0] == '\0') return 0;
    while (src[i]) {
        if (src[i] == '/' || i >= MAX_FILENAME - 1) return 0;
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return 1;
}

// Split path into components. Return number of components.
// Contoh: "/home/user/file.txt" → {"home","user","file.txt"}
static int split_path(const char* path, char components[MAX_PATH/2][MAX_FILENAME]) {
    int count = 0;
    int i = 0, j = 0;
    
    if (!path || path[0] == '\0') return 0;
    
    // Skip leading slash
    if (path[0] == '/') i = 1;
    
    while (path[i]) {
        if (path[i] == '/') {
            if (j > 0) {
                components[count][j] = '\0';
                count++;
                if (count >= MAX_PATH / 2) return -1;
                j = 0;
            }
        } else {
            if (j >= MAX_FILENAME - 1) return -1;
            components[count][j++] = path[i];
        }
        i++;
    }
    if (j > 0) {
        components[count][j] = '\0';
        count++;
        if (count >= MAX_PATH / 2) return -1;
    }
    return count;
}

// --- Inisialisasi ---

static int vfs_update_file_if_needed(const char* path, const char* data, int size);
// v38.85 forward decls (defined further below; needed by vfs_init + walker)
static int vfs_walk_path(const char* path, int nofollow_last);
static int vfs_get_node_nofollow(const char* path);
static int vfs_proc_lazy_lookup(int cur, const char* comp, int probe);
static void vfs_proc_purge_stale(void);
// v38.91: /proc/sys seeding (called from both vfs_init paths, defined below)
void vfs_proc_sys_seed(int proc_node);
// v38.96: tmpfs seeding creates /tmp before the walker/users see the tree
static int vfs_create_node_unlocked(const char* name, fs_type_t type, int parent);
void write_serial_hex(uint32_t n);

// Seed apps/music.wav from /ext2/music.wav (debloat v38.81): the canonical
// copy lives on ext2 (host-seeded by scripts/seed_ext2.sh); VFS keeps the
// working copy the media apps open. Missing/corrupt source = skip silently
// (players report the missing file themselves). Returns 1 when (re)wrote.
static int vfs_seed_music_from_ext2(void) {
    int node = vfs_get_node("/ext2/music.wav");
    if (node < 0) return 0;
    int sz = fs_nodes[node].size;
    if (sz <= 44 || sz > 1024 * 1024) return 0;   // plausible WAV bounds
    char* buf = (char*)kmalloc((uint32_t)sz);
    if (!buf) return 0;
    int rd = vfs_read_file("/ext2/music.wav", buf, sz);
    int changed = 0;
    if (rd == sz) changed = vfs_update_file_if_needed("apps/music.wav", buf, sz);
    kfree(buf);
    if (changed) write_serial_string("[VFS] seeded apps/music.wav from /ext2\n");
    return changed;
}

static int vfs_update_file_if_needed(const char* path, const char* data, int size) {
    int node = vfs_get_node(path);
    if (node < 0) {
        vfs_create_file(path);
        vfs_write_file(path, data, size);
        return 1;
    } else {
        if (fs_nodes[node].size != size) {
            vfs_write_file(path, data, size);
            return 1;
        }
        // Same size, possibly different bytes: compare the CONTENT, not
        // just the length. v38.169: the size-only check meant an app whose
        // rebuild happened to land on the same length was never replaced,
        // so the boot kept running a stale copy (the TLS client kept its old
        // verify code even though the kernel had the new one embedded).
        // The read is bounded by the file's own size.
        if (size > 0) {
            extern int vfs_read_file(const char* path, char* buf, int max_size);
            char* cur = (char*)kmalloc((uint32_t)size);
            if (cur) {
                int rd = vfs_read_file(path, cur, size);
                int same = (rd == size);
                if (same) {
                    for (int i = 0; i < size; i++) {
                        if (cur[i] != data[i]) { same = 0; break; }
                    }
                }
                kfree(cur);
                if (!same) {
                    write_serial_string("[VFS] content differs, rewriting: ");
                    write_serial_string(path);
                    write_serial_string("\n");
                    vfs_write_file(path, data, size);
                    return 1;
                }
            }
        }
    }
    return 0;
}

// Set while vfs_init() seeds the built-in apps: vfs_write_file() skips its
// per-file vfs_save() (256 node-table sectors each) so a fresh-disk rebuild
// is ONE write at the end of init instead of ~30 — the old behavior took
// minutes at first boot after a layout change. Seeding is boot-time only;
// runtime writes (shell echo > file, etc.) still save immediately.
static int vfs_seeding = 0;

// Seed a 160 KB pattern file (v38.25) used by apps/bigread.mct to benchmark
// multi-sector PIO: 160 KB > PCACHE_MAX_FILE (128 KB), so the page cache
// never absorbs it and every read is a real disk read. Pattern = byte index
// mod 256, which bigread verifies. No-op when the file already exists.
static int vfs_seed_bench_big(void) {
    extern int vfs_get_node(const char* path);
    const char* path = "/bench.big";
    if (vfs_get_node(path) >= 0) return 0;
    const int bsize = 160 * 1024;
    char* buf = (char*)kmalloc(bsize);
    if (!buf) return 0;
    for (int i = 0; i < bsize; i++) buf[i] = (char)(i & 0xFF);
    vfs_create_file(path);
    vfs_write_file(path, buf, bsize);
    kfree(buf);
    write_serial_string("[VFS] seeded /bench.big\n");
    return 1;
}

// Drop every VFS node under `node` (in_use = 0) WITHOUT touching the on-disk
// filesystem — used at mount time so a removable/external filesystem (FAT32)
// is re-built from its real disk contents every boot instead of trusting
// stale nodes persisted in the MECTOVFS node table. The mount point itself
// is kept. Public for the runtime mount layer (vfs_mount.c).
// ---------------------------------------------------------------------------
// v38.96: tmpfs — RAM-backed file content ("mount" at /tmp).
//
// Design notes:
//  * FS_RAM_DIR / FS_RAM_FILE nodes live in the SAME fs_nodes table as
//    everything else (so lookup/walk/list/perm code is shared), but their
//    CONTENT lives in kmalloc'd buffers tracked by this side table.
//  * The node table persists to disk (vfs_save), but the side table below
//    does NOT: fs_nodes[i].data_sector stays 0 for RAM nodes, and vfs_init()
//    purges any stale FS_RAM_* records left by a previous boot — tmpfs is
//    volatile by definition. Nothing in the persist path needs changing.
//  * No pointers are stored in the node table itself (that would risk
//    persisting heap addresses to disk); the side table is indexed in lockstep
//    by node index.
//  * Locking: every helper here must be called with vfs_lock held — callers
//    are the vfs_*_unlocked paths.
//  * Budget: VFS_TMPFS_MAX_BYTES global (kmalloc enforces the real ceiling,
//    this keeps a pathological workload from starving the rest of the heap).
// ---------------------------------------------------------------------------
#define TMPFS_MAX_FILE (256 * 1024)   // per-file cap, matches the fd write path

static char*  tmpfs_buf[MAX_NODES];    // buffer per node index (NULL = none)
static int    tmpfs_cap[MAX_NODES];    // allocated capacity (bytes)
static uint32_t tmpfs_used = 0;        // global committed bytes

static int vfs_is_ram_type(fs_type_t t) {
    return t == FS_RAM_DIR || t == FS_RAM_FILE;
}

// Free one node's buffer (caller holds vfs_lock).
static void tmpfs_free_node(int i) {
    if (i < 0 || i >= MAX_NODES) return;
    if (tmpfs_buf[i]) {
        tmpfs_used -= (uint32_t)tmpfs_cap[i];
        kfree(tmpfs_buf[i]);
        tmpfs_buf[i] = NULL;
    }
    tmpfs_cap[i] = 0;
}

// Release every RAM buffer (boot purge + shutdown). Caller holds vfs_lock.
static void tmpfs_free_all(void) {
    for (int i = 0; i < MAX_NODES; i++) tmpfs_free_node(i);
    tmpfs_used = 0;
}

// Drop stale FS_RAM_* records left on disk by a previous boot (tmpfs is
// volatile): clears in_use + frees buffers. Mirrors the /proc purge shape.
// Caller holds vfs_lock.
static void vfs_purge_stale_tmpfs(void) {
    tmpfs_free_all();
    int n = 0;
    for (int i = 1; i < MAX_NODES; i++) {
        if (fs_nodes[i].in_use && vfs_is_ram_type(fs_nodes[i].type)) {
            pcache_invalidate(i);
            fs_nodes[i].in_use = 0;
            fs_nodes[i].size = 0;
            fs_nodes[i].data_sector = 0;
            n++;
        }
    }
    if (n) {
        write_serial_string("[VFS] purged stale tmpfs node(s) from previous boot\n");
    }
}

// (Re)create the /tmp RAM directory. Caller holds vfs_lock (init path).
static void vfs_seed_tmpfs(void) {
    int tmp = vfs_find_in_dir("tmp", 0);
    if (tmp < 0 || !vfs_is_ram_type(fs_nodes[tmp].type)) {
        // Fresh disk: node does not exist (or exists as a plain dir from an
        // older image — replace it, RAM semantics win).
        if (tmp >= 0) {
            vfs_clear_children(tmp);
            pcache_invalidate(tmp);
            fs_nodes[tmp].in_use = 0;
        }
        tmp = vfs_create_node_unlocked("tmp", FS_RAM_DIR, 0);
        if (tmp < 0) {
            write_serial_string("[VFS] tmpfs seed failed (node table full?)\n");
            return;
        }
    }        // idempotent: an existing FS_RAM_DIR /tmp just gets its children dropped
    vfs_clear_children(tmp);
    write_serial_string("[VFS] tmpfs mounted at /tmp\n");
}

// Grow a RAM file's buffer to hold `newsz` bytes. Returns 0 on success.
// Caller holds vfs_lock.
static int tmpfs_grow(int node, int newsz) {
    if (newsz > TMPFS_MAX_FILE) return -1;
    if (tmpfs_cap[node] >= newsz) return 0;
    // Round capacity to 512B to bound realloc churn; keep the global budget.
    int want = (newsz + 511) & ~511;
    int delta = want - tmpfs_cap[node];
    if ((uint32_t)delta > VFS_TMPFS_MAX_BYTES - tmpfs_used) return -1; // ENOSPC
    char* nb = (char*)kmalloc((uint32_t)want);
    if (!nb) return -1;
    if (tmpfs_buf[node]) {
        int keep = fs_nodes[node].size;
        if (keep > newsz) keep = newsz;
        if (keep > 0) memcpy(nb, tmpfs_buf[node], keep);
        // Hole between old EOF and the new capacity reads as zeros (POSIX).
        for (int i = keep; i < want; i++) nb[i] = 0;
        tmpfs_used -= (uint32_t)tmpfs_cap[node];
        kfree(tmpfs_buf[node]);
    } else {
        for (int i = 0; i < want; i++) nb[i] = 0;
    }
    tmpfs_buf[node] = nb;
    tmpfs_cap[node] = want;
    tmpfs_used += (uint32_t)want;
    return 0;
}

// Offset read from a RAM file. Len was already clamped by the caller.
// No ata_lock — nothing touches the disk. Caller holds vfs_lock.
static int tmpfs_read_range(int node, int offset, char* buf, int len) {
    if (!tmpfs_buf[node]) return 0;              // empty file: EOF
    if (offset >= fs_nodes[node].size) return 0; // EOF
    if (len > fs_nodes[node].size - offset) len = fs_nodes[node].size - offset;
    memcpy(buf, tmpfs_buf[node] + offset, len);
    return len;
}

// Whole-file read used by the legacy (path-based) read path.
static int tmpfs_read_whole(int node, char* buf, int max_size) {
    int size = fs_nodes[node].size;
    if (size > max_size) size = max_size;
    if (size <= 0) { if (max_size > 0) buf[0] = '\0'; return 0; }
    int r = tmpfs_read_range(node, 0, buf, size);
    if (r >= 0 && r < max_size) buf[r] = '\0';
    return r;
}

// Overwrite a RAM file with `size` bytes (whole-file write semantics,
// matching the native FS_FILE path). Caller holds vfs_lock.
static int tmpfs_write_whole(int node, const char* data, int size) {
    if (size > TMPFS_MAX_FILE) return -3;        // EFBIG-ish
    if (tmpfs_grow(node, size) != 0) return -3;
    if (size > 0) memcpy(tmpfs_buf[node], data, size);
    fs_nodes[node].size = size;
    pcache_invalidate(node);
    return size;
}

// Free the RAM buffers of a tmpfs mount point and every node under it, and
// drop those nodes. Called by umount of a MOUNT_TMPFS; /tmp shutdown reuses
// it. Caller holds vfs_lock.
void vfs_tmpfs_free_subtree(int mount_node) {
    if (mount_node < 0 || mount_node >= MAX_NODES) return;
    for (int i = 1; i < MAX_NODES; i++) {
        if (fs_nodes[i].in_use && vfs_is_ram_type(fs_nodes[i].type) &&
            fs_nodes[i].parent == mount_node) {
            tmpfs_free_node(i);
            pcache_invalidate(i);
            fs_nodes[i].in_use = 0;
            fs_nodes[i].size = 0;
            fs_nodes[i].data_sector = 0;
        }
    }
    // The mount point itself keeps its type (restored by umount), but any
    // residual buffer on it (a tmpfs whose root was written as a file) frees.
    tmpfs_free_node(mount_node);
}

// v38.96: offset-aware write into a tmpfs file. Called from the fd write
// fast path with fd_lock held — takes only vfs_lock (leaf below fd_lock in
// the established ordering). append=1 forces the write at EOF (O_APPEND).
// Grows the buffer on demand; short-writes at the per-file cap (POSIX-ish
// EFBIG as a partial write). Returns bytes written.
int vfs_write_file_offset(int node, int offset, const char* buf, int len, int append) {
    if (node < 0 || node >= MAX_NODES || !fs_nodes[node].in_use) return -1;
    if (fs_nodes[node].type != FS_RAM_FILE) return -1;
    if (len < 0) return -1;
    vfs_lock_acquire();
    int off = append ? fs_nodes[node].size : offset;
    if (off < 0 || off > TMPFS_MAX_FILE || len > TMPFS_MAX_FILE) {
        vfs_lock_release();
        return -1;
    }
    int64_t end = (int64_t)off + (int64_t)len;
    if (end > TMPFS_MAX_FILE) {
        len = TMPFS_MAX_FILE - off;   // partial write up to the cap
        if (len <= 0) { vfs_lock_release(); return -1; }
        end = off + len;
    }
    if (tmpfs_grow(node, (int)end) != 0) { vfs_lock_release(); return -3; }
    // Hole between the old EOF and the write offset reads as zeros (POSIX).
    // tmpfs_grow zero-fills new capacity, but a shrink (whole-file write)
    // leaves stale bytes past the new EOF — re-zero [size, off) explicitly.
    for (int i = fs_nodes[node].size; i < off; i++) tmpfs_buf[node][i] = 0;
    if (len > 0) memcpy(tmpfs_buf[node] + off, buf, len);
    if (end > fs_nodes[node].size) fs_nodes[node].size = (int)end;
    pcache_invalidate(node);
    vfs_lock_release();
    return len;
}

void vfs_clear_children(int node) {
    if (node < 0 || node >= MAX_NODES) return;
    int changed;
    do {
        changed = 0;
        for (int i = 0; i < MAX_NODES; i++) {
            if (!fs_nodes[i].in_use) continue;
            int p = fs_nodes[i].parent;
            int is_descendant = 0;
            int hops = 0;
            while (p >= 0 && hops++ < MAX_NODES) {
                if (p == node) { is_descendant = 1; break; }
                if (!fs_nodes[p].in_use) break;
                p = fs_nodes[p].parent;
            }
            if (is_descendant) {
                pcache_invalidate(i);
                tmpfs_free_node(i);   // v38.96: RAM content dies with the node
                fs_nodes[i].in_use = 0;
                fs_nodes[i].size = 0;
                fs_nodes[i].data_sector = 0;
                changed = 1;
            }
        }
    } while (changed);
}

// v38.96: current tmpfs committed bytes (procfs meminfo).
uint32_t tmpfs_used_get(void) {
    vfs_lock_acquire();
    uint32_t u = tmpfs_used;
    vfs_lock_release();
    return u;
}

void vfs_init() {
    write_serial_string("[VFS] init start\n");
    pcache_init();
    mount_init();   // runtime mount table (v38.42); boot mounts register below
    vfs_seeding = 1;
    // Coba load dari disk
    if (vfs_load()) {
        write_serial_string("[VFS] loaded ok\n");
        write_serial_string("[VFS] calling vfs_get_node(/dev)\n");
        int dev_node_check = vfs_get_node("/dev");
        write_serial_string("[VFS] vfs_get_node(/dev) returned: ");
        write_serial_hex(dev_node_check);
        write_serial_string("\n");
        if (dev_node_check < 0) {
            write_serial_string("[VFS] creating /dev\n");
            int dev_node = vfs_create_node("dev", FS_DIR, 0);
            write_serial_string("[VFS] vfs_create_node dev returned: ");
            write_serial_hex(dev_node);
            write_serial_string("\n");
            if (dev_node >= 0) {
                vfs_create_node("null", FS_DEV, dev_node);
                vfs_create_node("zero", FS_DEV, dev_node);
                vfs_create_node("random", FS_DEV, dev_node);
                write_serial_string("[VFS] saving /dev nodes...\n");
                vfs_save();
                write_serial_string("[VFS] saved /dev nodes\n");
            }
        }
        
        // Virtual /proc filesystem: FS_PROC nodes whose content is generated
        // on the fly at read time (tasks, meminfo, cpuinfo, uptime, version,
        // dmesg). The directory itself may already exist on disk, so create
        // only the nodes that are missing — a fresh /proc gets all of them,
        // an upgraded disk gets just the new ones (e.g. dmesg).
        // v38.85: the node table (including /proc/<pid> entries) persists on
        // disk, so a load from disk can resurrect PIDs from a previous boot.
        // They point at processes that no longer exist — purge them before
        // anything walks /proc. (Node 0 "root" is protected; this only drops
        // in_use flags, so it runs before the first resolver call below.)
        vfs_proc_purge_stale();
        // v38.96: tmpfs is volatile — the loaded node table may carry
        // FS_RAM_* records from a previous boot whose RAM content is gone.
        // Free any buffers and drop the stale nodes, then mount /tmp fresh.
        vfs_purge_stale_tmpfs();
        vfs_seed_tmpfs();
        if (vfs_get_node("/proc") < 0) {
            int proc_node = vfs_create_node("proc", FS_DIR, 0);
            if (proc_node >= 0) {
                vfs_create_node("tasks", FS_PROC, proc_node);
                vfs_create_node("meminfo", FS_PROC, proc_node);
                vfs_create_node("cpuinfo", FS_PROC, proc_node);
                vfs_create_node("uptime", FS_PROC, proc_node);
                vfs_create_node("version", FS_PROC, proc_node);
                vfs_create_node("dmesg", FS_PROC, proc_node);
                vfs_create_node("atastats", FS_PROC, proc_node);
                write_serial_string("[VFS] created /proc nodes\n");
            }
        } else {
            // /proc exists but may predate a node added later (e.g. dmesg).
            // Add missing nodes so an upgraded disk gains them without a
            // full disk rebuild. vfs_create_node is idempotent per name;
            // get_node first to avoid duplicates on repeat boots.
            int proc_node = vfs_get_node("/proc");
            if (vfs_get_node("/proc/dmesg") < 0) {
                vfs_create_node("dmesg", FS_PROC, proc_node);
                write_serial_string("[VFS] added /proc/dmesg node\n");
            }
            if (vfs_get_node("/proc/atastats") < 0) {
                vfs_create_node("atastats", FS_PROC, proc_node);
                write_serial_string("[VFS] added /proc/atastats node\n");
            }
            vfs_proc_sys_seed(proc_node);   // v38.91: /proc/sys tunables
        }
        
        // v38.85: /bin with the canonical `term` symlink — `cat /bin/term`
        // and `run /bin/term` resolve through the walker to apps/terminal.mct.
        // Idempotent: get_node first to avoid duplicates on repeat boots.
        if (vfs_get_node("/bin") < 0) {
            int bin_node = vfs_create_node("bin", FS_DIR, 0);
            if (bin_node >= 0) {
                vfs_symlink("/bin/term", "/apps/terminal.mct");
                write_serial_string("[VFS] created /bin with term symlink\n");
            }
        } else if (vfs_get_node_nofollow("/bin/term") < 0) {
            vfs_symlink("/bin/term", "/apps/terminal.mct");
            write_serial_string("[VFS] added /bin/term symlink\n");
        } else {
            // v38.85.1: repair a stale/partial node — a symlink whose pad is
            // empty or whose target is relative gets rewritten to the
            // canonical absolute target so the boot link always resolves.
            int t = vfs_get_node_nofollow("/bin/term");
            if (t >= 0 && fs_nodes[t].type == FS_SYMLINK) {
                const char* want = "/apps/terminal.mct";
                if (fs_nodes[t].pad[0] != '/' || strncmp(fs_nodes[t].pad, want, VFS_SYMLINK_MAX) != 0) {
                    int k = 0;
                    for (; want[k] && k < VFS_SYMLINK_MAX - 1; k++) fs_nodes[t].pad[k] = want[k];
                    fs_nodes[t].pad[k] = '\0';
                    write_serial_string("[VFS] repaired /bin/term target\n");
                }
            }
        }
        
        // CRITICAL: Reset current_dir to root during init.
        // vfs_load() restores current_dir from disk, but if user previously
        // cd'd to a non-root dir (e.g., /home), all relative paths below
        // would resolve against that dir instead of root, causing NOT FOUND.
        set_current_dir(0);
        
        write_serial_string("[VFS] checking apps dir\n");
        // Ensure apps directory exists
        int apps_node = vfs_get_node("apps");
        write_serial_string("[VFS] apps dir node is: ");
        write_serial_hex(apps_node);
        write_serial_string("\n");
        if (apps_node < 0) {
            write_serial_string("[VFS] creating apps dir\n");
            apps_node = vfs_create_node("apps", FS_DIR, 0);
            write_serial_string("[VFS] apps dir created at: ");
            write_serial_hex(apps_node);
            write_serial_string("\n");
        }
        
        int changed = 0;
        // Always update core apps to latest kernel version for dev if needed
        extern uint8_t _binary_snake_mct_start[];
        extern uint8_t _binary_snake_mct_end[];
        changed += vfs_update_file_if_needed("apps/snake.mct", (const char*)_binary_snake_mct_start, _binary_snake_mct_end - _binary_snake_mct_start);

        extern uint8_t _binary_libc_mct_start[];
        extern uint8_t _binary_libc_mct_end[];
        changed += vfs_update_file_if_needed("apps/libc.mct", (const char*)_binary_libc_mct_start, _binary_libc_mct_end - _binary_libc_mct_start);

        extern uint8_t _binary_calc_mct_start[];
        extern uint8_t _binary_calc_mct_end[];
        changed += vfs_update_file_if_needed("apps/calc.mct", (const char*)_binary_calc_mct_start, _binary_calc_mct_end - _binary_calc_mct_start);

        extern uint8_t _binary_gcalc_mct_start[];
        extern uint8_t _binary_gcalc_mct_end[];
        changed += vfs_update_file_if_needed("apps/gcalc.mct", (const char*)_binary_gcalc_mct_start, _binary_gcalc_mct_end - _binary_gcalc_mct_start);

        extern uint8_t _binary_clock_mct_start[];
        extern uint8_t _binary_clock_mct_end[];
        changed += vfs_update_file_if_needed("apps/clock.mct", (const char*)_binary_clock_mct_start, _binary_clock_mct_end - _binary_clock_mct_start);

        extern uint8_t _binary_volume_mct_start[];
        extern uint8_t _binary_volume_mct_end[];
        changed += vfs_update_file_if_needed("apps/volume.mct", (const char*)_binary_volume_mct_start, _binary_volume_mct_end - _binary_volume_mct_start);

        extern uint8_t _binary_mplayer_mct_start[];
        extern uint8_t _binary_mplayer_mct_end[];
        changed += vfs_update_file_if_needed("apps/mplayer.mct", (const char*)_binary_mplayer_mct_start, _binary_mplayer_mct_end - _binary_mplayer_mct_start);

        // Large uncached benchmark file (v38.25): 160 KB > PCACHE_MAX_FILE, so
        // every read pays the disk — the multi-sector PIO path (bigread.mct).
        changed += vfs_seed_bench_big();

    extern uint8_t _binary_hello_mct_start[];
    extern uint8_t _binary_hello_mct_end[];
    changed += vfs_update_file_if_needed("apps/hello.mct", (const char*)_binary_hello_mct_start, _binary_hello_mct_end - _binary_hello_mct_start);
    extern uint8_t _binary_keyshow_mct_start[];
    extern uint8_t _binary_keyshow_mct_end[];
    changed += vfs_update_file_if_needed("apps/keyshow.mct", (const char*)_binary_keyshow_mct_start, _binary_keyshow_mct_end - _binary_keyshow_mct_start);

        extern uint8_t _binary_sysinfo_mct_start[];
        extern uint8_t _binary_sysinfo_mct_end[];
        changed += vfs_update_file_if_needed("apps/sysinfo.mct", (const char*)_binary_sysinfo_mct_start, _binary_sysinfo_mct_end - _binary_sysinfo_mct_start);

        extern uint8_t _binary_pci_mct_start[];
        extern uint8_t _binary_pci_mct_end[];
        changed += vfs_update_file_if_needed("apps/pci.mct", (const char*)_binary_pci_mct_start, _binary_pci_mct_end - _binary_pci_mct_start);

        extern uint8_t _binary_explorer_mct_start[];
        extern uint8_t _binary_explorer_mct_end[];
        changed += vfs_update_file_if_needed("apps/explorer.mct", (const char*)_binary_explorer_mct_start, _binary_explorer_mct_end - _binary_explorer_mct_start);

        extern uint8_t _binary_browser_mct_start[];
        extern uint8_t _binary_browser_mct_end[];
        changed += vfs_update_file_if_needed("apps/browser.mct", (const char*)_binary_browser_mct_start, _binary_browser_mct_end - _binary_browser_mct_start);

        // v38.169: the TLS 1.3 https client (linked with apps/lib/tls, like
        // browser.mct). `run fetch.mct https://host` fetches over TLS.
        extern uint8_t _binary_fetch_mct_start[];
        extern uint8_t _binary_fetch_mct_end[];
        changed += vfs_update_file_if_needed("apps/fetch.mct", (const char*)_binary_fetch_mct_start, _binary_fetch_mct_end - _binary_fetch_mct_start);

        extern uint8_t _binary_paint_mct_start[];
        extern uint8_t _binary_paint_mct_end[];
        changed += vfs_update_file_if_needed("apps/paint.mct", (const char*)_binary_paint_mct_start, _binary_paint_mct_end - _binary_paint_mct_start);

        extern uint8_t _binary_terminal_mct_start[];
        extern uint8_t _binary_terminal_mct_end[];
        changed += vfs_update_file_if_needed("apps/terminal.mct", (const char*)_binary_terminal_mct_start, _binary_terminal_mct_end - _binary_terminal_mct_start);

        extern uint8_t _binary_taskmgr_mct_start[];
        extern uint8_t _binary_taskmgr_mct_end[];
        changed += vfs_update_file_if_needed("apps/taskmgr.mct", (const char*)_binary_taskmgr_mct_start, _binary_taskmgr_mct_end - _binary_taskmgr_mct_start);

        extern uint8_t _binary_notepad_mct_start[];
        extern uint8_t _binary_notepad_mct_end[];
        changed += vfs_update_file_if_needed("apps/notepad.mct", (const char*)_binary_notepad_mct_start, _binary_notepad_mct_end - _binary_notepad_mct_start);

        extern uint8_t _binary_flappy_mct_start[];
        extern uint8_t _binary_flappy_mct_end[];
        changed += vfs_update_file_if_needed("apps/flappy.mct", (const char*)_binary_flappy_mct_start, _binary_flappy_mct_end - _binary_flappy_mct_start);

        // Fork demo (process model: fork/waitpid/signals)
        extern uint8_t _binary_forkdemo_mct_start[];
        extern uint8_t _binary_forkdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/forkdemo.mct", (const char*)_binary_forkdemo_mct_start, _binary_forkdemo_mct_end - _binary_forkdemo_mct_start);

        // /proc + symlink demo (v38.85)
        extern uint8_t _binary_procfsdemo_mct_start[];
        extern uint8_t _binary_procfsdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/procfsdemo.mct", (const char*)_binary_procfsdemo_mct_start, _binary_procfsdemo_mct_end - _binary_procfsdemo_mct_start);

        // /proc/sys + nice demo (v38.91)
        extern uint8_t _binary_procsysdemo_mct_start[];
        extern uint8_t _binary_procsysdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/procsysdemo.mct", (const char*)_binary_procsysdemo_mct_start, _binary_procsysdemo_mct_end - _binary_procsysdemo_mct_start);

        // tmpfs /tmp demo (v38.96)
        extern uint8_t _binary_tmpfsdemo_mct_start[];
        extern uint8_t _binary_tmpfsdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/tmpfsdemo.mct", (const char*)_binary_tmpfsdemo_mct_start, _binary_tmpfsdemo_mct_end - _binary_tmpfsdemo_mct_start);

        // FPU/SSE context-switch regression (v38.41)
        extern uint8_t _binary_fputest_mct_start[];
        extern uint8_t _binary_fputest_mct_end[];
        changed += vfs_update_file_if_needed("apps/fputest.mct", (const char*)_binary_fputest_mct_start, _binary_fputest_mct_end - _binary_fputest_mct_start);
        // Entropy/passwd-hash regression (v38.52)
        extern uint8_t _binary_hardening_test_mct_start[];
        extern uint8_t _binary_hardening_test_mct_end[];
        changed += vfs_update_file_if_needed("apps/hardening_test.mct", (const char*)_binary_hardening_test_mct_start, _binary_hardening_test_mct_end - _binary_hardening_test_mct_start);
        // W^X regression (v38.49): executing stack code must SIGSEGV
        extern uint8_t _binary_nxtest_mct_start[];
        extern uint8_t _binary_nxtest_mct_end[];
        changed += vfs_update_file_if_needed("apps/nxtest.mct", (const char*)_binary_nxtest_mct_start, _binary_nxtest_mct_end - _binary_nxtest_mct_start);
        // W^X regression (v38.164): executing code from an mmap'd page must
        // SIGSEGV. Same invariant as nxtest, different source of data — its
        // own task because nxtest is already dead by the time it would run.
        extern uint8_t _binary_mmapnx_mct_start[];
        extern uint8_t _binary_mmapnx_mct_end[];
        changed += vfs_update_file_if_needed("apps/mmapnx.mct", (const char*)_binary_mmapnx_mct_start, _binary_mmapnx_mct_end - _binary_mmapnx_mct_start);
        // TLS 1.3 engine self-test (v38.162): RFC/NIST vectors, OpenSSL-made
        // signature and certificate fixtures, and the X.509 path-building
        // rule. Runs entirely offline, so it is a gate rather than a demo.
        extern uint8_t _binary_tlsselftest_mct_start[];
        extern uint8_t _binary_tlsselftest_mct_end[];
        changed += vfs_update_file_if_needed("apps/tlsselftest.mct", (const char*)_binary_tlsselftest_mct_start, _binary_tlsselftest_mct_end - _binary_tlsselftest_mct_start);
        // Ring 3 direct-framebuffer demo (display-server foundation)
        extern uint8_t _binary_fbmap_mct_start[];
        extern uint8_t _binary_fbmap_mct_end[];
        changed += vfs_update_file_if_needed("apps/fbmap.mct", (const char*)_binary_fbmap_mct_start, _binary_fbmap_mct_end - _binary_fbmap_mct_start);

        // Exec demo (fork + exec + waitpid)
        extern uint8_t _binary_execdemo_mct_start[];
        extern uint8_t _binary_execdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/execdemo.mct", (const char*)_binary_execdemo_mct_start, _binary_execdemo_mct_end - _binary_execdemo_mct_start);
        extern uint8_t _binary_execchild_mct_start[];
        extern uint8_t _binary_execchild_mct_end[];
        changed += vfs_update_file_if_needed("apps/execchild.mct", (const char*)_binary_execchild_mct_start, _binary_execchild_mct_end - _binary_execchild_mct_start);

        // Shared memory demo
        extern uint8_t _binary_shmdemo_mct_start[];
        extern uint8_t _binary_shmdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/shmdemo.mct", (const char*)_binary_shmdemo_mct_start, _binary_shmdemo_mct_end - _binary_shmdemo_mct_start);

        // mmap demand-paging demo
        extern uint8_t _binary_mmapdemo_mct_start[];
        extern uint8_t _binary_mmapdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/mmapdemo.mct", (const char*)_binary_mmapdemo_mct_start, _binary_mmapdemo_mct_end - _binary_mmapdemo_mct_start);

        // file-backed mmap demo (mmap_file + msync)
        extern uint8_t _binary_mmapfiledemo_mct_start[];
        extern uint8_t _binary_mmapfiledemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/mmapfiledemo.mct", (const char*)_binary_mmapfiledemo_mct_start, _binary_mmapfiledemo_mct_end - _binary_mmapfiledemo_mct_start);

        // fsync()/periodic write-back demo (dirty mmap pages on disk)
        extern uint8_t _binary_syncfiledemo_mct_start[];
        extern uint8_t _binary_syncfiledemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/syncfiledemo.mct", (const char*)_binary_syncfiledemo_mct_start, _binary_syncfiledemo_mct_end - _binary_syncfiledemo_mct_start);

        // lseek/fstat/O_APPEND demo
        extern uint8_t _binary_lseekfiledemo_mct_start[];
        extern uint8_t _binary_lseekfiledemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/lseekfiledemo.mct", (const char*)_binary_lseekfiledemo_mct_start, _binary_lseekfiledemo_mct_end - _binary_lseekfiledemo_mct_start);

        // poll/select/getcwd/chdir/clock_gettime demo
        extern uint8_t _binary_pollselectdemo_mct_start[];
        extern uint8_t _binary_pollselectdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/pollselectdemo.mct", (const char*)_binary_pollselectdemo_mct_start, _binary_pollselectdemo_mct_end - _binary_pollselectdemo_mct_start);

        // PTY round-trip test (v38.170)
        extern uint8_t _binary_pty_test_mct_start[];
        extern uint8_t _binary_pty_test_mct_end[];
        changed += vfs_update_file_if_needed("apps/pty_test.mct", (const char*)_binary_pty_test_mct_start, _binary_pty_test_mct_end - _binary_pty_test_mct_start);

        // SYS_PLAY_SOUND ABI test (scripts/spk_test.py)
        extern uint8_t _binary_spk_test_mct_start[];
        extern uint8_t _binary_spk_test_mct_end[];
        changed += vfs_update_file_if_needed("apps/spk_test.mct", (const char*)_binary_spk_test_mct_start, _binary_spk_test_mct_end - _binary_spk_test_mct_start);

        // FAT32 demo app (exercises the drive-3 FAT32 filesystem)
        extern uint8_t _binary_fat32demo_mct_start[];
        extern uint8_t _binary_fat32demo_mct_end[];
        changed += vfs_update_file_if_needed("apps/fat32demo.mct", (const char*)_binary_fat32demo_mct_start, _binary_fat32demo_mct_end - _binary_fat32demo_mct_start);

        // v38.159: write-result demo for scripts/wfail_test.py (F1).
        extern uint8_t _binary_wfiledemo_mct_start[];
        extern uint8_t _binary_wfiledemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/wfiledemo.mct", (const char*)_binary_wfiledemo_mct_start, _binary_wfiledemo_mct_end - _binary_wfiledemo_mct_start);

        // v38.165: concurrent CMOS read-consistency detector for
        // scripts/rtc_test.py — four SYS_GET_TIME readers on four cores.
        extern uint8_t _binary_rtc_stress_mct_start[];
        extern uint8_t _binary_rtc_stress_mct_end[];
        changed += vfs_update_file_if_needed("apps/rtc_stress.mct", (const char*)_binary_rtc_stress_mct_start, _binary_rtc_stress_mct_end - _binary_rtc_stress_mct_start);

        // first Rust Ring 3 app (no_std freestanding)
        extern uint8_t _binary_rusthello_mct_start[];
        extern uint8_t _binary_rusthello_mct_end[];
        changed += vfs_update_file_if_needed("apps/rusthello.mct", (const char*)_binary_rusthello_mct_start, _binary_rusthello_mct_end - _binary_rusthello_mct_start);

        // lazy zero page + heap/stack demand-paging demo
        extern uint8_t _binary_demandtest_mct_start[];
        extern uint8_t _binary_demandtest_mct_end[];
        changed += vfs_update_file_if_needed("apps/demandtest.mct", (const char*)_binary_demandtest_mct_start, _binary_demandtest_mct_end - _binary_demandtest_mct_start);

        // SIGSEGV delivery test (NULL dereference)
        extern uint8_t _binary_segvtest_mct_start[];
        extern uint8_t _binary_segvtest_mct_end[];
        changed += vfs_update_file_if_needed("apps/segvtest.mct", (const char*)_binary_segvtest_mct_start, _binary_segvtest_mct_end - _binary_segvtest_mct_start);

        // Ctrl+C interrupt demo (infinite loop)
        extern uint8_t _binary_looper_mct_start[];
        extern uint8_t _binary_looper_mct_end[];
        changed += vfs_update_file_if_needed("apps/looper.mct", (const char*)_binary_looper_mct_start, _binary_looper_mct_end - _binary_looper_mct_start);
        extern uint8_t _binary_tcpserver_mct_start[];
        extern uint8_t _binary_tcpserver_mct_end[];
        changed += vfs_update_file_if_needed("apps/tcpserver.mct", (const char*)_binary_tcpserver_mct_start, _binary_tcpserver_mct_end - _binary_tcpserver_mct_start);

        // #UD exception-handler test (executes ud2, must be killed cleanly)
        extern uint8_t _binary_crashme_mct_start[];
        extern uint8_t _binary_crashme_mct_end[];
        changed += vfs_update_file_if_needed("apps/crashme.mct", (const char*)_binary_crashme_mct_start, _binary_crashme_mct_end - _binary_crashme_mct_start);

        // Window-manager capacity test (opens 12 windows)
        extern uint8_t _binary_winman_mct_start[];
        extern uint8_t _binary_winman_mct_end[];
        changed += vfs_update_file_if_needed("apps/winman.mct", (const char*)_binary_winman_mct_start, _binary_winman_mct_end - _binary_winman_mct_start);
        extern uint8_t _binary_sigdemo_mct_start[];
        extern uint8_t _binary_sigdemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/sigdemo.mct", (const char*)_binary_sigdemo_mct_start, _binary_sigdemo_mct_end - _binary_sigdemo_mct_start);
        extern uint8_t _binary_smpstress_mct_start[];
        extern uint8_t _binary_smpstress_mct_end[];
        changed += vfs_update_file_if_needed("apps/smpstress.mct", (const char*)_binary_smpstress_mct_start, _binary_smpstress_mct_end - _binary_smpstress_mct_start);
        extern uint8_t _binary_bgread_mct_start[];
        extern uint8_t _binary_bgread_mct_end[];
        changed += vfs_update_file_if_needed("apps/bgread.mct", (const char*)_binary_bgread_mct_start, _binary_bgread_mct_end - _binary_bgread_mct_start);

        // Ring 3 syscall fuzzer (random + hostile syscall args; kernel must
        // never panic — see scripts/fuzz_test.py)
        extern uint8_t _binary_fuzz_mct_start[];
        extern uint8_t _binary_fuzz_mct_end[];
        changed += vfs_update_file_if_needed("apps/fuzz.mct", (const char*)_binary_fuzz_mct_start, _binary_fuzz_mct_end - _binary_fuzz_mct_start);

        // Page-cache benchmark (cold vs cached read timing — see scripts/iocache_test.py)
        extern uint8_t _binary_iobench_mct_start[];
        extern uint8_t _binary_iobench_mct_end[];
        changed += vfs_update_file_if_needed("apps/iobench.mct", (const char*)_binary_iobench_mct_start, _binary_iobench_mct_end - _binary_iobench_mct_start);

        // Ownership & permission enforcement test (v38.23 — see scripts/perm_test.py)
        extern uint8_t _binary_permtest_mct_start[];
        extern uint8_t _binary_permtest_mct_end[];
        changed += vfs_update_file_if_needed("apps/permtest.mct", (const char*)_binary_permtest_mct_start, _binary_permtest_mct_end - _binary_permtest_mct_start);

        // TLS + clone() demo (v38.24 — see scripts/thread_test.py)
        extern uint8_t _binary_threaddemo_mct_start[];
        extern uint8_t _binary_threaddemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/threaddemo.mct", (const char*)_binary_threaddemo_mct_start, _binary_threaddemo_mct_end - _binary_threaddemo_mct_start);

        // Mutex + condvar demo (v38.27 — see scripts/cond_test.py)
        extern uint8_t _binary_conddemo_mct_start[];
        extern uint8_t _binary_conddemo_mct_end[];
        changed += vfs_update_file_if_needed("apps/conddemo.mct", (const char*)_binary_conddemo_mct_start, _binary_conddemo_mct_end - _binary_conddemo_mct_start);

        // Resource limits test (v38.28 — see scripts/rlimit_test.py)
        extern uint8_t _binary_rlimittest_mct_start[];
        extern uint8_t _binary_rlimittest_mct_end[];
        changed += vfs_update_file_if_needed("apps/rlimittest.mct", (const char*)_binary_rlimittest_mct_start, _binary_rlimittest_mct_end - _binary_rlimittest_mct_start);

        // Multi-sector PIO benchmark (v38.25 — see scripts/bigread_test.py)
        extern uint8_t _binary_bigread_mct_start[];
        extern uint8_t _binary_bigread_mct_end[];
        changed += vfs_update_file_if_needed("apps/bigread.mct", (const char*)_binary_bigread_mct_start, _binary_bigread_mct_end - _binary_bigread_mct_start);

        // Pipeline demo apps
        extern uint8_t _binary_pipegen_mct_start[];
        extern uint8_t _binary_pipegen_mct_end[];
        changed += vfs_update_file_if_needed("apps/pipegen.mct", (const char*)_binary_pipegen_mct_start, _binary_pipegen_mct_end - _binary_pipegen_mct_start);
        extern uint8_t _binary_piperead_mct_start[];
        extern uint8_t _binary_piperead_mct_end[];
        changed += vfs_update_file_if_needed("apps/piperead.mct", (const char*)_binary_piperead_mct_start, _binary_piperead_mct_end - _binary_piperead_mct_start);

        // ELF demo app (real ELF32 binary, not MCT)
        extern uint8_t _binary_elfdemo_elf_start[];
        extern uint8_t _binary_elfdemo_elf_end[];
        changed += vfs_update_file_if_needed("apps/elfdemo.elf", (const char*)_binary_elfdemo_elf_start, _binary_elfdemo_elf_end - _binary_elfdemo_elf_start);

        // Sync demo app (semaphore + futex test, ELF)
        extern uint8_t _binary_syncdemo_elf_start[];
        extern uint8_t _binary_syncdemo_elf_end[];
        changed += vfs_update_file_if_needed("apps/syncdemo.elf", (const char*)_binary_syncdemo_elf_start, _binary_syncdemo_elf_end - _binary_syncdemo_elf_start);

        // UDP test app (validates UDP syscall API)
        extern uint8_t _binary_udptest_elf_start[];
        extern uint8_t _binary_udptest_elf_end[];
        changed += vfs_update_file_if_needed("apps/udptest.elf", (const char*)_binary_udptest_elf_start, _binary_udptest_elf_end - _binary_udptest_elf_start);

        // Loadable kernel modules (v38.175): the module fixtures live under
        // /mods so `insmod /mods/hello.o` is a plain VFS path. Same embed +
        // update-if-changed rule as the apps, so a rebuilt fixture replaces
        // the boot's copy instead of drifting.
        {
            int mods_node = vfs_get_node("mods");
            if (mods_node < 0) mods_node = vfs_create_node("mods", FS_DIR, 0);
            extern uint8_t _binary_build_mods_hello_o_start[];
            extern uint8_t _binary_build_mods_hello_o_end[];
            extern uint8_t _binary_build_mods_badsym_o_start[];
            extern uint8_t _binary_build_mods_badsym_o_end[];
            extern uint8_t _binary_build_mods_badrel_o_start[];
            extern uint8_t _binary_build_mods_badrel_o_end[];
            extern uint8_t _binary_build_mods_notelf_txt_start[];
            extern uint8_t _binary_build_mods_notelf_txt_end[];
            changed += vfs_update_file_if_needed("mods/hello.o", (const char*)_binary_build_mods_hello_o_start, _binary_build_mods_hello_o_end - _binary_build_mods_hello_o_start);
            changed += vfs_update_file_if_needed("mods/badsym.o", (const char*)_binary_build_mods_badsym_o_start, _binary_build_mods_badsym_o_end - _binary_build_mods_badsym_o_start);
            changed += vfs_update_file_if_needed("mods/badrel.o", (const char*)_binary_build_mods_badrel_o_start, _binary_build_mods_badrel_o_end - _binary_build_mods_badrel_o_start);
            changed += vfs_update_file_if_needed("mods/notelf.txt", (const char*)_binary_build_mods_notelf_txt_start, _binary_build_mods_notelf_txt_end - _binary_build_mods_notelf_txt_start);
            // Refusal fixtures added by the final-review fix pass: no mod_init,
            // mod_init returns non-zero, and three crafted objects for the
            // bounds checks (huge NOBITS, overflowing r_offset, truncated ELF).
            extern uint8_t _binary_build_mods_noinit_o_start[];
            extern uint8_t _binary_build_mods_noinit_o_end[];
            extern uint8_t _binary_build_mods_initfail_o_start[];
            extern uint8_t _binary_build_mods_initfail_o_end[];
            extern uint8_t _binary_build_mods_hugebss_o_start[];
            extern uint8_t _binary_build_mods_hugebss_o_end[];
            extern uint8_t _binary_build_mods_badreloc_o_start[];
            extern uint8_t _binary_build_mods_badreloc_o_end[];
            extern uint8_t _binary_build_mods_truncelf_o_start[];
            extern uint8_t _binary_build_mods_truncelf_o_end[];
            changed += vfs_update_file_if_needed("mods/noinit.o", (const char*)_binary_build_mods_noinit_o_start, _binary_build_mods_noinit_o_end - _binary_build_mods_noinit_o_start);
            changed += vfs_update_file_if_needed("mods/initfail.o", (const char*)_binary_build_mods_initfail_o_start, _binary_build_mods_initfail_o_end - _binary_build_mods_initfail_o_start);
            changed += vfs_update_file_if_needed("mods/hugebss.o", (const char*)_binary_build_mods_hugebss_o_start, _binary_build_mods_hugebss_o_end - _binary_build_mods_hugebss_o_start);
            changed += vfs_update_file_if_needed("mods/badreloc.o", (const char*)_binary_build_mods_badreloc_o_start, _binary_build_mods_badreloc_o_end - _binary_build_mods_badreloc_o_start);
            changed += vfs_update_file_if_needed("mods/truncelf.o", (const char*)_binary_build_mods_truncelf_o_start, _binary_build_mods_truncelf_o_end - _binary_build_mods_truncelf_o_start);
            if (mods_node >= 0) {
                for (int i = 0; i < MAX_NODES; i++) {
                    if (!fs_nodes[i].in_use) continue;
                    if (fs_nodes[i].parent != mods_node) continue;
                    if (fs_nodes[i].type == FS_FILE) {
                        fs_nodes[i].mode = S_IRUSR|S_IWUSR|S_IRGRP|S_IROTH; // 0644
                    }
                }
            }
        }

        // Ownership & permissions (v38.23): /apps binaries are seeded
        // root-owned, so give them 0755 (rwxr-xr-x) — every user can read
        // AND execute them (execdemo uses SYS_EXEC, which now checks S_IXUSR).
        // Scripts/data stay 0644. Loop over all nodes under /apps.
        {
            int apps_node = vfs_get_node("apps");
            for (int i = 0; i < MAX_NODES; i++) {
                if (!fs_nodes[i].in_use) continue;
                if (fs_nodes[i].parent != apps_node) continue;
                if (fs_nodes[i].type == FS_FILE) {
                    fs_nodes[i].mode = S_IRUSR|S_IWUSR|S_IXUSR|S_IRGRP|S_IXGRP|S_IROTH|S_IXOTH; // 0755
                }
            }
        }

        if (changed > 0) {
            write_serial_string("[VFS] saving...\n");
            vfs_save();
            write_serial_string("[VFS] saved ok\n");
        }
        
        // Phase 2: Ext2 Filesystem on Drive 1
        extern int ext2_init(int drive);
        extern void ext2_populate_vfs(uint32_t inode_num, int vfs_parent_node);
        write_serial_string("[VFS] ext2_init...\n");
        if (ext2_init(1) == 0) {
            write_serial_string("[VFS] ext2 ok\n");
            int ext2_node = vfs_get_node("ext2");
            if (ext2_node < 0) {
                ext2_node = vfs_create_node("ext2", FS_EXT2_DIR, 0);
            } else {
                // The mount point must be ext2-backed: create/write/delete
                // hooks only fire under an FS_EXT2_DIR parent, and older
                // versions saved the node as a plain FS_DIR.
                fs_nodes[ext2_node].type = FS_EXT2_DIR;
            }
            if (ext2_node >= 0) {
                // Mount point must point at the ext2 root directory inode (2),
                // otherwise create/write hooks would pass inode 0.
                fs_nodes[ext2_node].ext2_inode = 2;
                // v38.111: like FAT32 below, ext2 is an external volume whose
                // nodes are rebuilt from the image every boot. Without this the
                // node table PERSISTED by the previous boot (vfs_save) is still
                // there, and populate's vfs_create_node then hits the stale
                // /baseq3 entry, returns -2, and SKIPS the whole recursion —
                // the guest browses last boot's tree while reading this image's
                // files (a staged scripts/*.shader was invisible this way).
                vfs_clear_children(ext2_node);
                ext2_populate_vfs(2, ext2_node); // Inode 2 is the root directory
                mount_register(ext2_node, MOUNT_EXT2, 1, 2);
            }
        }
        
        // Phase 3: FAT32 on Drive 3 (secondary slave — drive 2 is the CD-ROM)
        extern int fat32_init(int drive);
        extern void fat32_populate_vfs(uint32_t root_cluster, int vfs_parent_node);
        extern uint32_t fat32_root_cluster(void);
        write_serial_string("[VFS] fat32_init...\n");
        if (fat32_init(3) == 0) {
            write_serial_string("[VFS] fat32 ok\n");
            int fat_node = vfs_get_node("fat32");
            if (fat_node < 0) {
                fat_node = vfs_create_node("fat32", FS_FAT32_DIR, 0);
            } else {
                // The mount point must be fat32-backed: create/write/delete
                // hooks only fire under an FS_FAT32_DIR parent.
                fs_nodes[fat_node].type = FS_FAT32_DIR;
            }
            if (fat_node >= 0) {
                // FAT32 is an external, mutable volume: rebuild the whole
                // subtree from the disk every boot (stale persisted nodes
                // from an older image must not survive).
                vfs_clear_children(fat_node);
                fs_nodes[fat_node].data_sector = (int)fat32_root_cluster();
                fat32_populate_vfs(fat32_root_cluster(), fat_node);
                mount_register(fat_node, MOUNT_FAT32, 3, fat32_root_cluster());
            }
        }
        
        // Media seed (debloat v38.81): apps/music.wav comes from /ext2 —
        // this must run AFTER the backend volumes are mounted+populated.
        vfs_seed_music_from_ext2();
        
        // We always start at root (dir 0) when booting
        set_current_dir(0);
        
        // Flush the seeded node table + app files in one write. The per-file
        // saves were suppressed above (vfs_seeding) so a fresh-disk rebuild
        // costs a single 256-sector write, not ~30.
        vfs_seeding = 0;
        vfs_save();
        write_serial_string("[VFS] init done\n");
        return;
    }
    
    // No filesystem on disk — build the tree from scratch (fresh disk).
    vfs_seeding = 1;
    
    // Tidak ada filesystem — buat root directory
    memset(fs_nodes, 0, sizeof(fs_nodes));
    fs_nodes[0].in_use = 1;
    fs_nodes[0].parent = -1;
    fs_nodes[0].type = FS_DIR;
    strcpy(fs_nodes[0].name, "/");
    fs_nodes[0].size = 0;
    // Root is the shared seed dir: uid 0 (kernel) but 0777 so the single
    // user can create files anywhere (v38.23 ownership model).
    fs_nodes[0].uid = ROOT_UID;
    fs_nodes[0].gid = 0;
    fs_nodes[0].mode = 0x1FF;
    set_current_dir(0);
    
    // Buat home directory default
    int home_node = vfs_create_node("home", FS_DIR, 0);
    if (home_node >= 0) {
        vfs_create_node("user", FS_DIR, home_node);
    }
    
    // Populate dengan beberapa file demo
    vfs_create_file("readme.txt");
    vfs_write_file("readme.txt", "Welcome to Mectov OS v15.0!\n\nThis is a hobby operating system.\nUse 'help' for commands.\n", 95);
    
    vfs_create_file("hello.txt");
    vfs_write_file("hello.txt", "Hello, World!\n", 14);
    
    // Buat directory apps untuk .mct files
    vfs_create_node("apps", FS_DIR, 0);
    
    // Inject gcalc.mct dari embedded binary ke VFS
    vfs_create_file("apps/gcalc.mct");
    vfs_write_file("apps/gcalc.mct", (const char*)_binary_gcalc_mct_start, gcalc_mct_size());

    // Fork demo (process model: fork/waitpid/signals)
    extern uint8_t _binary_forkdemo_mct_start[];
    extern uint8_t _binary_forkdemo_mct_end[];
    vfs_create_file("apps/forkdemo.mct");
    vfs_write_file("apps/forkdemo.mct", (const char*)_binary_forkdemo_mct_start, _binary_forkdemo_mct_end - _binary_forkdemo_mct_start);

    // /proc + symlink demo (v38.85)
    extern uint8_t _binary_procfsdemo_mct_start[];
    extern uint8_t _binary_procfsdemo_mct_end[];
    vfs_create_file("apps/procfsdemo.mct");
    vfs_write_file("apps/procfsdemo.mct", (const char*)_binary_procfsdemo_mct_start, _binary_procfsdemo_mct_end - _binary_procfsdemo_mct_start);

    // /proc/sys + nice demo (v38.91)
    extern uint8_t _binary_procsysdemo_mct_start[];
    extern uint8_t _binary_procsysdemo_mct_end[];
    vfs_create_file("apps/procsysdemo.mct");
    vfs_write_file("apps/procsysdemo.mct", (const char*)_binary_procsysdemo_mct_start, _binary_procsysdemo_mct_end - _binary_procsysdemo_mct_start);

    // tmpfs /tmp demo (v38.96)
    extern uint8_t _binary_tmpfsdemo_mct_start[];
    extern uint8_t _binary_tmpfsdemo_mct_end[];
    vfs_create_file("apps/tmpfsdemo.mct");
    vfs_write_file("apps/tmpfsdemo.mct", (const char*)_binary_tmpfsdemo_mct_start, _binary_tmpfsdemo_mct_end - _binary_tmpfsdemo_mct_start);

    // FPU/SSE context-switch regression (v38.41)
    extern uint8_t _binary_fputest_mct_start[];
    extern uint8_t _binary_fputest_mct_end[];
    vfs_create_file("apps/fputest.mct");
    vfs_write_file("apps/fputest.mct", (const char*)_binary_fputest_mct_start, _binary_fputest_mct_end - _binary_fputest_mct_start);
    extern uint8_t _binary_hardening_test_mct_start[];
    extern uint8_t _binary_hardening_test_mct_end[];
    vfs_create_file("apps/hardening_test.mct");
    vfs_write_file("apps/hardening_test.mct", (const char*)_binary_hardening_test_mct_start, _binary_hardening_test_mct_end - _binary_hardening_test_mct_start);
    extern uint8_t _binary_tlsselftest_mct_start[];
    extern uint8_t _binary_tlsselftest_mct_end[];
    vfs_create_file("apps/tlsselftest.mct");
    vfs_write_file("apps/tlsselftest.mct", (const char*)_binary_tlsselftest_mct_start, _binary_tlsselftest_mct_end - _binary_tlsselftest_mct_start);
    extern uint8_t _binary_nxtest_mct_start[];
    extern uint8_t _binary_nxtest_mct_end[];
    vfs_create_file("apps/nxtest.mct");
    vfs_write_file("apps/nxtest.mct", (const char*)_binary_nxtest_mct_start, _binary_nxtest_mct_end - _binary_nxtest_mct_start);
    extern uint8_t _binary_mmapnx_mct_start[];
    extern uint8_t _binary_mmapnx_mct_end[];
    vfs_create_file("apps/mmapnx.mct");
    vfs_write_file("apps/mmapnx.mct", (const char*)_binary_mmapnx_mct_start, _binary_mmapnx_mct_end - _binary_mmapnx_mct_start);
    extern uint8_t _binary_fbmap_mct_start[];
    extern uint8_t _binary_fbmap_mct_end[];
    vfs_create_file("apps/fbmap.mct");
    vfs_write_file("apps/fbmap.mct", (const char*)_binary_fbmap_mct_start, _binary_fbmap_mct_end - _binary_fbmap_mct_start);

    // Exec demo apps
    extern uint8_t _binary_execdemo_mct_start[];
    extern uint8_t _binary_execdemo_mct_end[];
    vfs_create_file("apps/execdemo.mct");
    vfs_write_file("apps/execdemo.mct", (const char*)_binary_execdemo_mct_start, _binary_execdemo_mct_end - _binary_execdemo_mct_start);
    extern uint8_t _binary_execchild_mct_start[];
    extern uint8_t _binary_execchild_mct_end[];
    vfs_create_file("apps/execchild.mct");
    vfs_write_file("apps/execchild.mct", (const char*)_binary_execchild_mct_start, _binary_execchild_mct_end - _binary_execchild_mct_start);

    // Shared memory demo
    extern uint8_t _binary_shmdemo_mct_start[];
    extern uint8_t _binary_shmdemo_mct_end[];
    vfs_create_file("apps/shmdemo.mct");
    vfs_write_file("apps/shmdemo.mct", (const char*)_binary_shmdemo_mct_start, _binary_shmdemo_mct_end - _binary_shmdemo_mct_start);

    // mmap demand-paging demo
    extern uint8_t _binary_mmapdemo_mct_start[];
    extern uint8_t _binary_mmapdemo_mct_end[];
    vfs_create_file("apps/mmapdemo.mct");
    vfs_write_file("apps/mmapdemo.mct", (const char*)_binary_mmapdemo_mct_start, _binary_mmapdemo_mct_end - _binary_mmapdemo_mct_start);

    // file-backed mmap demo (mmap_file + msync)
    extern uint8_t _binary_mmapfiledemo_mct_start[];
    extern uint8_t _binary_mmapfiledemo_mct_end[];
    vfs_create_file("apps/mmapfiledemo.mct");
    vfs_write_file("apps/mmapfiledemo.mct", (const char*)_binary_mmapfiledemo_mct_start, _binary_mmapfiledemo_mct_end - _binary_mmapfiledemo_mct_start);

    // fsync()/periodic write-back demo (dirty mmap pages on disk)
    extern uint8_t _binary_syncfiledemo_mct_start[];
    extern uint8_t _binary_syncfiledemo_mct_end[];
    vfs_create_file("apps/syncfiledemo.mct");
    vfs_write_file("apps/syncfiledemo.mct", (const char*)_binary_syncfiledemo_mct_start, _binary_syncfiledemo_mct_end - _binary_syncfiledemo_mct_start);

    // lseek/fstat/O_APPEND demo
    extern uint8_t _binary_lseekfiledemo_mct_start[];
    extern uint8_t _binary_lseekfiledemo_mct_end[];
    vfs_create_file("apps/lseekfiledemo.mct");
    vfs_write_file("apps/lseekfiledemo.mct", (const char*)_binary_lseekfiledemo_mct_start, _binary_lseekfiledemo_mct_end - _binary_lseekfiledemo_mct_start);

    // poll/select/getcwd/chdir/clock_gettime demo
    extern uint8_t _binary_pollselectdemo_mct_start[];
    extern uint8_t _binary_pollselectdemo_mct_end[];
    vfs_create_file("apps/pollselectdemo.mct");
    vfs_write_file("apps/pollselectdemo.mct", (const char*)_binary_pollselectdemo_mct_start, _binary_pollselectdemo_mct_end - _binary_pollselectdemo_mct_start);

    // PTY round-trip test (v38.170)
    extern uint8_t _binary_pty_test_mct_start[];
    extern uint8_t _binary_pty_test_mct_end[];
    vfs_create_file("apps/pty_test.mct");
    vfs_write_file("apps/pty_test.mct", (const char*)_binary_pty_test_mct_start, _binary_pty_test_mct_end - _binary_pty_test_mct_start);

    // SYS_PLAY_SOUND ABI test (scripts/spk_test.py)
    extern uint8_t _binary_spk_test_mct_start[];
    extern uint8_t _binary_spk_test_mct_end[];
    vfs_create_file("apps/spk_test.mct");
    vfs_write_file("apps/spk_test.mct", (const char*)_binary_spk_test_mct_start, _binary_spk_test_mct_end - _binary_spk_test_mct_start);

    extern uint8_t _binary_fat32demo_mct_start[];
    extern uint8_t _binary_fat32demo_mct_end[];
    vfs_create_file("apps/fat32demo.mct");
    vfs_write_file("apps/fat32demo.mct", (const char*)_binary_fat32demo_mct_start, _binary_fat32demo_mct_end - _binary_fat32demo_mct_start);

    extern uint8_t _binary_wfiledemo_mct_start[];
    extern uint8_t _binary_wfiledemo_mct_end[];
    vfs_create_file("apps/wfiledemo.mct");
    vfs_write_file("apps/wfiledemo.mct", (const char*)_binary_wfiledemo_mct_start, _binary_wfiledemo_mct_end - _binary_wfiledemo_mct_start);

    extern uint8_t _binary_rtc_stress_mct_start[];
    extern uint8_t _binary_rtc_stress_mct_end[];
    vfs_create_file("apps/rtc_stress.mct");
    vfs_write_file("apps/rtc_stress.mct", (const char*)_binary_rtc_stress_mct_start, _binary_rtc_stress_mct_end - _binary_rtc_stress_mct_start);

    // first Rust Ring 3 app (no_std freestanding)
    extern uint8_t _binary_rusthello_mct_start[];
    extern uint8_t _binary_rusthello_mct_end[];
    vfs_create_file("apps/rusthello.mct");
    vfs_write_file("apps/rusthello.mct", (const char*)_binary_rusthello_mct_start, _binary_rusthello_mct_end - _binary_rusthello_mct_start);

    // lazy zero page + heap/stack demand-paging demo
    extern uint8_t _binary_demandtest_mct_start[];
    extern uint8_t _binary_demandtest_mct_end[];
    vfs_create_file("apps/demandtest.mct");
    vfs_write_file("apps/demandtest.mct", (const char*)_binary_demandtest_mct_start, _binary_demandtest_mct_end - _binary_demandtest_mct_start);

    // SIGSEGV delivery test (NULL dereference)
    extern uint8_t _binary_segvtest_mct_start[];
    extern uint8_t _binary_segvtest_mct_end[];
    vfs_create_file("apps/segvtest.mct");
    vfs_write_file("apps/segvtest.mct", (const char*)_binary_segvtest_mct_start, _binary_segvtest_mct_end - _binary_segvtest_mct_start);

    // Ctrl+C interrupt demo (infinite loop)
    extern uint8_t _binary_looper_mct_start[];
    extern uint8_t _binary_looper_mct_end[];
    vfs_create_file("apps/looper.mct");
    vfs_write_file("apps/looper.mct", (const char*)_binary_looper_mct_start, _binary_looper_mct_end - _binary_looper_mct_start);
    extern uint8_t _binary_tcpserver_mct_start[];
    extern uint8_t _binary_tcpserver_mct_end[];
    vfs_create_file("apps/tcpserver.mct");
    vfs_write_file("apps/tcpserver.mct", (const char*)_binary_tcpserver_mct_start, _binary_tcpserver_mct_end - _binary_tcpserver_mct_start);
    // #UD exception-handler test
    extern uint8_t _binary_crashme_mct_start[];
    extern uint8_t _binary_crashme_mct_end[];
    vfs_create_file("apps/crashme.mct");
    vfs_write_file("apps/crashme.mct", (const char*)_binary_crashme_mct_start, _binary_crashme_mct_end - _binary_crashme_mct_start);
    // Window-manager capacity test
    extern uint8_t _binary_winman_mct_start[];
    extern uint8_t _binary_winman_mct_end[];
    vfs_create_file("apps/winman.mct");
    vfs_write_file("apps/winman.mct", (const char*)_binary_winman_mct_start, _binary_winman_mct_end - _binary_winman_mct_start);
    extern uint8_t _binary_sigdemo_mct_start[];
    extern uint8_t _binary_sigdemo_mct_end[];
    vfs_create_file("apps/sigdemo.mct");
    vfs_write_file("apps/sigdemo.mct", (const char*)_binary_sigdemo_mct_start, _binary_sigdemo_mct_end - _binary_sigdemo_mct_start);
    extern uint8_t _binary_smpstress_mct_start[];
    extern uint8_t _binary_smpstress_mct_end[];
    vfs_create_file("apps/smpstress.mct");
    vfs_write_file("apps/smpstress.mct", (const char*)_binary_smpstress_mct_start, _binary_smpstress_mct_end - _binary_smpstress_mct_start);
    extern uint8_t _binary_bgread_mct_start[];
    extern uint8_t _binary_bgread_mct_end[];
    vfs_create_file("apps/bgread.mct");
    vfs_write_file("apps/bgread.mct", (const char*)_binary_bgread_mct_start, _binary_bgread_mct_end - _binary_bgread_mct_start);

    // Ring 3 syscall fuzzer
    extern uint8_t _binary_fuzz_mct_start[];
    extern uint8_t _binary_fuzz_mct_end[];
    vfs_create_file("apps/fuzz.mct");
    vfs_write_file("apps/fuzz.mct", (const char*)_binary_fuzz_mct_start, _binary_fuzz_mct_end - _binary_fuzz_mct_start);

    // Page-cache benchmark
    extern uint8_t _binary_iobench_mct_start[];
    extern uint8_t _binary_iobench_mct_end[];
    vfs_create_file("apps/iobench.mct");
    vfs_write_file("apps/iobench.mct", (const char*)_binary_iobench_mct_start, _binary_iobench_mct_end - _binary_iobench_mct_start);

    extern uint8_t _binary_permtest_mct_start[];
    extern uint8_t _binary_permtest_mct_end[];
    vfs_create_file("apps/permtest.mct");
    vfs_write_file("apps/permtest.mct", (const char*)_binary_permtest_mct_start, _binary_permtest_mct_end - _binary_permtest_mct_start);

    extern uint8_t _binary_threaddemo_mct_start[];
    extern uint8_t _binary_threaddemo_mct_end[];
    vfs_create_file("apps/threaddemo.mct");
    vfs_write_file("apps/threaddemo.mct", (const char*)_binary_threaddemo_mct_start, _binary_threaddemo_mct_end - _binary_threaddemo_mct_start);
    extern uint8_t _binary_conddemo_mct_start[];
    extern uint8_t _binary_conddemo_mct_end[];
    vfs_create_file("apps/conddemo.mct");
    vfs_write_file("apps/conddemo.mct", (const char*)_binary_conddemo_mct_start, _binary_conddemo_mct_end - _binary_conddemo_mct_start);

    extern uint8_t _binary_rlimittest_mct_start[];
    extern uint8_t _binary_rlimittest_mct_end[];
    vfs_create_file("apps/rlimittest.mct");
    vfs_write_file("apps/rlimittest.mct", (const char*)_binary_rlimittest_mct_start, _binary_rlimittest_mct_end - _binary_rlimittest_mct_start);

    extern uint8_t _binary_bigread_mct_start[];
    extern uint8_t _binary_bigread_mct_end[];
    vfs_create_file("apps/bigread.mct");
    vfs_write_file("apps/bigread.mct", (const char*)_binary_bigread_mct_start, _binary_bigread_mct_end - _binary_bigread_mct_start);

    // Pipeline demo apps
    extern uint8_t _binary_pipegen_mct_start[];
    extern uint8_t _binary_pipegen_mct_end[];
    vfs_create_file("apps/pipegen.mct");
    vfs_write_file("apps/pipegen.mct", (const char*)_binary_pipegen_mct_start, _binary_pipegen_mct_end - _binary_pipegen_mct_start);
    extern uint8_t _binary_piperead_mct_start[];
    extern uint8_t _binary_piperead_mct_end[];
    vfs_create_file("apps/piperead.mct");
    vfs_write_file("apps/piperead.mct", (const char*)_binary_piperead_mct_start, _binary_piperead_mct_end - _binary_piperead_mct_start);

    // Inject hello.mct
    vfs_create_file("apps/hello.mct");
    vfs_write_file("apps/hello.mct", (const char*)_binary_hello_mct_start, hello_mct_size());

    // Inject keyshow.mct
    vfs_create_file("apps/keyshow.mct");
    vfs_write_file("apps/keyshow.mct", (const char*)_binary_keyshow_mct_start, _binary_keyshow_mct_end - _binary_keyshow_mct_start);

    // Inject clock.mct
    extern uint8_t _binary_clock_mct_start[];
    extern uint8_t _binary_clock_mct_end[];
    vfs_create_file("apps/clock.mct");
    vfs_write_file("apps/clock.mct", (const char*)_binary_clock_mct_start, _binary_clock_mct_end - _binary_clock_mct_start);

    // Volume / media player / music (optional sound apps)
    extern uint8_t _binary_volume_mct_start[];
    extern uint8_t _binary_volume_mct_end[];
    vfs_create_file("apps/volume.mct");
    vfs_write_file("apps/volume.mct", (const char*)_binary_volume_mct_start, _binary_volume_mct_end - _binary_volume_mct_start);
    extern uint8_t _binary_mplayer_mct_start[];
    extern uint8_t _binary_mplayer_mct_end[];
    vfs_create_file("apps/mplayer.mct");
    vfs_write_file("apps/mplayer.mct", (const char*)_binary_mplayer_mct_start, _binary_mplayer_mct_end - _binary_mplayer_mct_start);

    // Large uncached benchmark file (v38.25): 160 KB > PCACHE_MAX_FILE, so
    // every read pays the disk — the multi-sector PIO path (bigread.mct).
    vfs_seed_bench_big();

    // Inject snake.mct
    extern uint8_t _binary_snake_mct_start[];
    extern uint8_t _binary_snake_mct_end[];
    vfs_create_file("apps/snake.mct");
    vfs_write_file("apps/snake.mct", (const char*)_binary_snake_mct_start, _binary_snake_mct_end - _binary_snake_mct_start);

    // Inject sysinfo.mct
    extern uint8_t _binary_sysinfo_mct_start[];
    extern uint8_t _binary_sysinfo_mct_end[];
    vfs_create_file("apps/sysinfo.mct");
    vfs_write_file("apps/sysinfo.mct", (const char*)_binary_sysinfo_mct_start, _binary_sysinfo_mct_end - _binary_sysinfo_mct_start);

    // Inject pci.mct
    extern uint8_t _binary_pci_mct_start[];
    extern uint8_t _binary_pci_mct_end[];
    vfs_create_file("apps/pci.mct");
    vfs_write_file("apps/pci.mct", (const char*)_binary_pci_mct_start, _binary_pci_mct_end - _binary_pci_mct_start);

    // Inject explorer.mct
    extern uint8_t _binary_explorer_mct_start[];
    extern uint8_t _binary_explorer_mct_end[];
    vfs_create_file("apps/explorer.mct");
    vfs_write_file("apps/explorer.mct", (const char*)_binary_explorer_mct_start, _binary_explorer_mct_end - _binary_explorer_mct_start);

    // Inject browser.mct
    extern uint8_t _binary_browser_mct_start[];
    extern uint8_t _binary_browser_mct_end[];
    vfs_create_file("apps/browser.mct");
    vfs_write_file("apps/browser.mct", (const char*)_binary_browser_mct_start, _binary_browser_mct_end - _binary_browser_mct_start);

    // Inject fetch.mct (v38.169) — the TLS 1.3 https client.
    extern uint8_t _binary_fetch_mct_start[];
    extern uint8_t _binary_fetch_mct_end[];
    vfs_create_file("apps/fetch.mct");
    vfs_write_file("apps/fetch.mct", (const char*)_binary_fetch_mct_start, _binary_fetch_mct_end - _binary_fetch_mct_start);

    // Inject paint.mct
    extern uint8_t _binary_paint_mct_start[];
    extern uint8_t _binary_paint_mct_end[];
    vfs_create_file("apps/paint.mct");
    vfs_write_file("apps/paint.mct", (const char*)_binary_paint_mct_start, _binary_paint_mct_end - _binary_paint_mct_start);

    // Inject terminal.mct
    vfs_create_file("apps/terminal.mct");
    vfs_write_file("apps/terminal.mct", (const char*)_binary_terminal_mct_start, _binary_terminal_mct_end - _binary_terminal_mct_start);
    
    // Task Manager & Editor (New Ring 3 apps)
    vfs_create_file("apps/taskmgr.mct");
    vfs_write_file("apps/taskmgr.mct", (const char*)_binary_taskmgr_mct_start, _binary_taskmgr_mct_end - _binary_taskmgr_mct_start);
    vfs_create_file("apps/notepad.mct");
    vfs_write_file("apps/notepad.mct", (const char*)_binary_notepad_mct_start, _binary_notepad_mct_end - _binary_notepad_mct_start);
    
    // Flappy Bird Game
    vfs_create_file("apps/flappy.mct");
    vfs_write_file("apps/flappy.mct", (const char*)_binary_flappy_mct_start, _binary_flappy_mct_end - _binary_flappy_mct_start);
    
    // Shared Library
    extern uint8_t _binary_libc_mct_start[];
    extern uint8_t _binary_libc_mct_end[];
    vfs_create_file("apps/libc.mct");
    vfs_write_file("apps/libc.mct", (const char*)_binary_libc_mct_start, _binary_libc_mct_end - _binary_libc_mct_start);

    // ELF demo app (real ELF32 binary)
    extern uint8_t _binary_elfdemo_elf_start[];
    extern uint8_t _binary_elfdemo_elf_end[];
    vfs_create_file("apps/elfdemo.elf");
    vfs_write_file("apps/elfdemo.elf", (const char*)_binary_elfdemo_elf_start, _binary_elfdemo_elf_end - _binary_elfdemo_elf_start);

    // Sync demo app (semaphore + futex test, ELF)
    extern uint8_t _binary_syncdemo_elf_start[];
    extern uint8_t _binary_syncdemo_elf_end[];
    vfs_create_file("apps/syncdemo.elf");
    vfs_write_file("apps/syncdemo.elf", (const char*)_binary_syncdemo_elf_start, _binary_syncdemo_elf_end - _binary_syncdemo_elf_start);

    // UDP test app (validates UDP syscall API)
    extern uint8_t _binary_udptest_elf_start[];
    extern uint8_t _binary_udptest_elf_end[];
    vfs_create_file("apps/udptest.elf");
    vfs_write_file("apps/udptest.elf", (const char*)_binary_udptest_elf_start, _binary_udptest_elf_end - _binary_udptest_elf_start);
    
    // Calc
    extern uint8_t _binary_calc_mct_start[];
    extern uint8_t _binary_calc_mct_end[];
    vfs_create_file("apps/calc.mct");
    vfs_write_file("apps/calc.mct", (const char*)_binary_calc_mct_start, _binary_calc_mct_end - _binary_calc_mct_start);

    // Loadable kernel modules (v38.175): the fresh-format path builds /apps by
    // hand, so /mods has to be created here too. The update-in-place path
    // above carries its own copy; a gate boot on a zeroed disk.img uses THIS
    // one, which is why /mods was missing there and every insmod said
    // "missing file" while every local (already-seeded) image worked.
    {
        int mods_node = vfs_create_node("mods", FS_DIR, 0);
        if (mods_node >= 0) {
            extern uint8_t _binary_build_mods_hello_o_start[];
            extern uint8_t _binary_build_mods_hello_o_end[];
            extern uint8_t _binary_build_mods_badsym_o_start[];
            extern uint8_t _binary_build_mods_badsym_o_end[];
            extern uint8_t _binary_build_mods_badrel_o_start[];
            extern uint8_t _binary_build_mods_badrel_o_end[];
            extern uint8_t _binary_build_mods_notelf_txt_start[];
            extern uint8_t _binary_build_mods_notelf_txt_end[];
            extern uint8_t _binary_build_mods_noinit_o_start[];
            extern uint8_t _binary_build_mods_noinit_o_end[];
            extern uint8_t _binary_build_mods_initfail_o_start[];
            extern uint8_t _binary_build_mods_initfail_o_end[];
            extern uint8_t _binary_build_mods_hugebss_o_start[];
            extern uint8_t _binary_build_mods_hugebss_o_end[];
            extern uint8_t _binary_build_mods_badreloc_o_start[];
            extern uint8_t _binary_build_mods_badreloc_o_end[];
            extern uint8_t _binary_build_mods_truncelf_o_start[];
            extern uint8_t _binary_build_mods_truncelf_o_end[];
            struct { const char* name; const uint8_t* s; const uint8_t* e; } mods[] = {
                { "mods/hello.o",    _binary_build_mods_hello_o_start,    _binary_build_mods_hello_o_end },
                { "mods/badsym.o",   _binary_build_mods_badsym_o_start,   _binary_build_mods_badsym_o_end },
                { "mods/badrel.o",   _binary_build_mods_badrel_o_start,   _binary_build_mods_badrel_o_end },
                { "mods/notelf.txt", _binary_build_mods_notelf_txt_start, _binary_build_mods_notelf_txt_end },
                { "mods/noinit.o",   _binary_build_mods_noinit_o_start,   _binary_build_mods_noinit_o_end },
                { "mods/initfail.o", _binary_build_mods_initfail_o_start, _binary_build_mods_initfail_o_end },
                { "mods/hugebss.o",  _binary_build_mods_hugebss_o_start,  _binary_build_mods_hugebss_o_end },
                { "mods/badreloc.o", _binary_build_mods_badreloc_o_start, _binary_build_mods_badreloc_o_end },
                { "mods/truncelf.o", _binary_build_mods_truncelf_o_start, _binary_build_mods_truncelf_o_end },
            };
            for (unsigned i = 0; i < sizeof(mods)/sizeof(mods[0]); i++) {
                vfs_create_file(mods[i].name);
                vfs_write_file(mods[i].name, (const char*)mods[i].s,
                               (int)(mods[i].e - mods[i].s));
            }
        }
    }

    vfs_save();

        // v38.85: same stale-/proc/<pid> purge for the fresh-format path.
        // Phase 1: UNIX-like /dev filesystem
        vfs_proc_purge_stale();
        // v38.96: fresh table — zero RAM buffers, then mount tmpfs at /tmp.
        tmpfs_free_all();
        vfs_seed_tmpfs();
        int dev_node = vfs_create_node("dev", FS_DIR, 0);
    if (dev_node >= 0) {
        vfs_create_node("null", FS_DEV, dev_node);
        vfs_create_node("zero", FS_DEV, dev_node);
        vfs_create_node("random", FS_DEV, dev_node);
    }
    
    // Phase 1b: virtual /proc filesystem (dynamic content on read)
    int proc_node = vfs_create_node("proc", FS_DIR, 0);
    if (proc_node >= 0) {
        vfs_create_node("tasks", FS_PROC, proc_node);
        vfs_create_node("meminfo", FS_PROC, proc_node);
        vfs_create_node("cpuinfo", FS_PROC, proc_node);
        vfs_create_node("uptime", FS_PROC, proc_node);
        vfs_create_node("version", FS_PROC, proc_node);
        vfs_create_node("dmesg", FS_PROC, proc_node);
        vfs_create_node("atastats", FS_PROC, proc_node);        vfs_proc_sys_seed(proc_node);   // v38.91: /proc/sys tunables
        write_serial_string("[VFS] created /proc nodes\n");
    }
    
    // v38.85: /bin with the canonical `term` symlink.
    int bin_node = vfs_create_node("bin", FS_DIR, 0);
    if (bin_node >= 0) {
        vfs_symlink("/bin/term", "/apps/terminal.mct");
    }
    
    // Phase 2: Ext2 Filesystem on Drive 1
    extern int ext2_init(int drive);
    extern void ext2_populate_vfs(uint32_t inode_num, int vfs_parent_node);
    if (ext2_init(1) == 0) {
        int ext2_node = vfs_get_node("ext2");
        if (ext2_node < 0) {
            ext2_node = vfs_create_node("ext2", FS_EXT2_DIR, 0);
        } else {
            fs_nodes[ext2_node].type = FS_EXT2_DIR;
        }
        if (ext2_node >= 0) {
            fs_nodes[ext2_node].ext2_inode = 2; // mount point = root dir inode
            // Rebuild from the image, never from the persisted table (v38.111):
            // a stale /baseq3 child makes populate's vfs_create_node return -2
            // and the recursion into that subtree is skipped entirely.
            vfs_clear_children(ext2_node);
            ext2_populate_vfs(2, ext2_node);    // Inode 2 is the root directory
            mount_register(ext2_node, MOUNT_EXT2, 1, 2);
        }
    }
    
    // Phase 3: FAT32 on Drive 3 (secondary slave — drive 2 is the CD-ROM)
    extern int fat32_init(int drive);
    extern void fat32_populate_vfs(uint32_t root_cluster, int vfs_parent_node);
    extern uint32_t fat32_root_cluster(void);
    if (fat32_init(3) == 0) {
        int fat_node = vfs_get_node("fat32");
        if (fat_node < 0) {
            fat_node = vfs_create_node("fat32", FS_FAT32_DIR, 0);
        } else {
            fs_nodes[fat_node].type = FS_FAT32_DIR;
        }
        if (fat_node >= 0) {
            // FAT32 is an external, mutable volume: rebuild the whole subtree
            // from the disk every boot (see vfs_clear_children).
            vfs_clear_children(fat_node);
            fs_nodes[fat_node].data_sector = (int)fat32_root_cluster();
            fat32_populate_vfs(fat32_root_cluster(), fat_node);
            mount_register(fat_node, MOUNT_FAT32, 3, fat32_root_cluster());
        }
    }
    
    // Media seed (debloat v38.81): apps/music.wav comes from /ext2 —
    // this must run AFTER the backend volumes are mounted+populated.
    vfs_seed_music_from_ext2();
    
    // Flush the seeded tree in one write (per-file saves were suppressed by
    // vfs_seeding); runtime writes save immediately again from here on.
    vfs_seeding = 0;
    vfs_save();
}

// --- Simpan / Load dari ATA ---
// Layout constants live in vfs.h (single source of truth: shell's `df` and
// the allocator below both depend on VFS_DATA_START / VFS_DISK_SECTORS).

// v38.157 batched node-table writer (defined below, next to vfs_save_unlocked).
static int vfs_node_table_write(void);

// Magic signature: 8 bytes + 2 bytes version + 6 bytes reserved = 16 bytes in sector 0
// v38.159: returns 0 when the metadata AND the node table reached the disk,
// -1 otherwise. A file whose node record never made it does not survive a
// remount, so a caller that reports "stored" while this failed is lying — the
// user-visible write paths below now check it.
static int vfs_save_unlocked() {
    unsigned char meta[512];
    memset(meta, 0, 512);
    
    // Write magic + metadata
    meta[0] = 'M'; meta[1] = 'E'; meta[2] = 'C'; meta[3] = 'T';
    meta[4] = 'O'; meta[5] = 'V'; meta[6] = 'F'; meta[7] = 'S';  // "MECTOVFS"
    meta[8] = VFS_LAYOUT_VERSION;  // Version major (2 = 256-node table)
    meta[9] = 0x00;                // Version minor
    
    // Current dir index
    int cur_dir = get_current_dir();
    meta[16] = (unsigned char)(cur_dir & 0xFF);
    meta[17] = (unsigned char)((cur_dir >> 8) & 0xFF);
    
    // Node count (for quick validation)
    int count = 0;
    for (int i = 0; i < MAX_NODES; i++) if (fs_nodes[i].in_use) count++;
    meta[18] = (unsigned char)(count & 0xFF);
    meta[19] = (unsigned char)((count >> 8) & 0xFF);
    
    // v38.74: ata_write_sector() now reports failure (e.g. no disk attached —
    // floating-bus status 0x00/0xFF is detected up front in ata.c). Log once
    // and bail instead of grinding through every sector of the node table.
    if (block_write(0, VFS_MAGIC_SECTOR, 1, meta) < 0) {
        write_serial_string("[VFS] save failed: ATA write error (disk attached?)\n");
        return -1;
    }

    // v38.157: the node table is VFS_NODE_SECTORS * 512 = 1 MB (2048 sectors).
    // It used to go out one single-sector PIO command at a time, each with its
    // own CACHE FLUSH, with vfs_lock held and IRQs disabled — thousands of
    // VM exits and host flushes inside one cli window. A runtime
    // vfs_create_node (vfs_create_node -> vfs_save) is exactly what Q3's
    // startup does to /tmp/q3home, and under KVM the caller's core sat in
    // cli for seconds: the SMP watchdog declared CPU 1 HUNG with EIP at the
    // rep outsw in ata_write_sector_drive_io. Batch the table through the
    // multi-sector path instead (DMA when present): 16 transfers of up to
    // 128 sectors, one flush each, tens of ms total instead of seconds.
    if (vfs_node_table_write() != 0) return -1;
    return 0;
}

// The node table's batched writer. 128-sector pieces (BLOCK_BATCH_MAX, clamped
// again by ata_batch_limit at the 128-sector LBA boundary), zero-padded tail
// not needed — VFS_NODE_SECTORS is a whole number of 512-byte node records.
// Falls back to the old per-sector loop when the heap is unavailable (very
// early boot), where the I/O is still correct, just slow.
static int vfs_node_table_write(void) {
    unsigned char* p = (unsigned char*)fs_nodes;
    unsigned char* wbuf = (unsigned char*)kmalloc(BLOCK_BATCH_MAX * 512);
    if (!wbuf) {
        for (int i = 0; i < VFS_NODE_SECTORS; i++) {
            if (block_write(0, VFS_NODE_START + i, 1, p + (i * 512)) < 0) {
                write_serial_string("[VFS] save failed at node-table sector ");
                write_serial_hex((uint32_t)i);
                write_serial_string("\n");
                return -1;
            }
        }
        return 0;
    }
    int s = 0;
    while (s < VFS_NODE_SECTORS) {
        int batch = block_batch_limit((unsigned int)(VFS_NODE_START + s),
                                    VFS_NODE_SECTORS - s);
        memcpy(wbuf, p + s * 512, (uint32_t)batch * 512);
        if (block_write(0, (unsigned int)(VFS_NODE_START + s),
                                    batch, wbuf) < 0) {
            kfree(wbuf);
            write_serial_string("[VFS] save failed at node-table sector ");
            write_serial_hex((uint32_t)s);
            write_serial_string("\n");
            return -1;
        }
        s += batch;
    }
    kfree(wbuf);
    return 0;
}
int vfs_save() {
    vfs_lock_acquire();
    int rc = vfs_save_unlocked();
    vfs_lock_release();
    return rc;
}

static int vfs_load_unlocked() {
    unsigned char meta[512];
    // v38.74: honor the read status — with no disk this used to "succeed"
    // reading a 0x00-filled sector and then quietly rebuild over nothing.
    if (block_read(0, VFS_MAGIC_SECTOR, 1, meta) < 0) {
        write_serial_string("[VFS] load failed: ATA read error (disk attached?)\n");
        return 0;
    }
    // Check magic
    if (meta[0] != 'M' || meta[1] != 'E' || meta[2] != 'C' ||
        meta[3] != 'T' || meta[4] != 'O' || meta[5] != 'V' ||
        meta[6] != 'F' || meta[7] != 'S') {
        return 0;  // Not a valid VFS disk
    }
    // Layout mismatch: an image written with the old 64-node table must be
    // rebuilt, not half-loaded. Without this, nodes 64..255 read file data
    // as garbage and vfs_update_file_if_needed() finds phantom "files".
    if (meta[8] != VFS_LAYOUT_VERSION) {
        write_serial_string("[VFS] on-disk layout v");
        write_serial_hex(meta[8]);
        write_serial_string(" != expected v");
        write_serial_hex(VFS_LAYOUT_VERSION);
        write_serial_string(", rebuilding\n");
        return 0;
    }
    
    // Read node table
    unsigned char* p = (unsigned char*)fs_nodes;
    for (int i = 0; i < VFS_NODE_SECTORS; i++) {
        if (block_read(0, VFS_NODE_START + i, 1, p + (i * 512)) < 0) {
            write_serial_string("[VFS] load failed at node-table sector ");
            write_serial_hex((uint32_t)i);
            write_serial_string("\n");
            return 0;
        }
    }
    
    // Sanitize the on-disk node table. Names and parent links are attacker
    // controlled: a name with no NUL byte in its 32 bytes makes strtolower()/
    // strlen() walk off the node buffer (stack corruption), and an out-of-range
    // parent makes vfs_get_abs_path() index fs_nodes[] out of bounds.
    for (int i = 0; i < MAX_NODES; i++) {
        fs_nodes[i].name[MAX_FILENAME - 1] = '\0';
        if (fs_nodes[i].in_use &&
            (fs_nodes[i].parent < -1 || fs_nodes[i].parent >= MAX_NODES)) {
            fs_nodes[i].parent = 0;
        }
    }
    // A range-checked parent is not necessarily an ACYCLIC parent: a node
    // whose parent is itself (or A->B->A) made every ancestor walk spin
    // forever at boot. Break cycles here, at the trust boundary.
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use) continue;
        int p = fs_nodes[i].parent;
        int steps = 0;
        while (p >= 0 && p < MAX_NODES && steps++ <= MAX_NODES) {
            if (p == i) { fs_nodes[i].parent = 0; break; }
            if (!fs_nodes[p].in_use) break;
            p = fs_nodes[p].parent;
        }
        if (steps > MAX_NODES) fs_nodes[i].parent = 0;
    }
    
    // Restore current_dir
    int loaded_cd = meta[16] | (meta[17] << 8);
    if (loaded_cd < 0 || loaded_cd >= MAX_NODES || !fs_nodes[loaded_cd].in_use)
        loaded_cd = 0;
    set_current_dir(loaded_cd);

    // Check Root node
    if (!fs_nodes[0].in_use) {
        return 0; // Root missing, invalid disk state
    }
    
    return 1;
}
int vfs_load() {
    vfs_lock_acquire();
    int r = vfs_load_unlocked();
    vfs_lock_release();
    return r;
}

// --- Resolusi Path ---

// Resolve relative/absolute path menjadi absolute path string
static void vfs_resolve_path_unlocked(const char* path, char* resolved, int buf_size) {
    if (!path || path[0] == '\0') {
        // Default: current directory
        vfs_get_abs_path(get_current_dir(), resolved, buf_size);
        return;
    }
    
    if (path[0] == '/') {
        // Absolute path — copy langsung
        int i = 0;
        while (path[i] && i < buf_size - 1) {
            resolved[i] = path[i];
            i++;
        }
        resolved[i] = '\0';
        return;
    }
    
    // Relative path — resolve against current_dir
    char cur_path[MAX_PATH];
    vfs_get_abs_path(get_current_dir(), cur_path, MAX_PATH);
    
    int cur_len = strlen(cur_path);
    
    // Handle "." and ".." in relative path
    if (strcmp(path, ".") == 0) {
        strcpy(resolved, cur_path);
        return;
    }
    
    if (strcmp(path, "..") == 0) {
        // Go up from current directory
        int cur_cd = get_current_dir();
        if (cur_cd == 0) {
            strcpy(resolved, "/");
            return;
        }
        vfs_get_abs_path(fs_nodes[cur_cd].parent, resolved, buf_size);
        return;
    }
    
    // If current path is "/", just append
    if (cur_len == 1 && cur_path[0] == '/') {
        int i = 0;
        resolved[i++] = '/';
        int j = 0;
        while (path[j] && i < buf_size - 1) {
            resolved[i++] = path[j++];
        }
        resolved[i] = '\0';
        return;
    }
    
    // Otherwise: current_path + "/" + relative_path
    int i = 0;
    while (cur_path[i] && i < buf_size - 1) {
        resolved[i] = cur_path[i];
        i++;
    }
    if (i > 0 && resolved[i-1] != '/' && i < buf_size - 1) {
        resolved[i++] = '/';
    }
    int j = 0;
    while (path[j] && i < buf_size - 1) {
        resolved[i++] = path[j++];
    }
    resolved[i] = '\0';
}
void vfs_resolve_path(const char* path, char* resolved, int buf_size) {
    vfs_lock_acquire();
    vfs_resolve_path_unlocked(path,  resolved,  buf_size);
    vfs_lock_release();
}

// Dapatkan absolute path dari node index
static int vfs_get_abs_path_unlocked(int node_idx, char* buf, int buf_size) {
    if (node_idx < 0 || node_idx >= MAX_NODES || !fs_nodes[node_idx].in_use) {
        strcpy(buf, "?");
        return -1;
    }
    
    // Build path from node up to root
    char stack[16][MAX_FILENAME];
    int sp = 0;
    int cur = node_idx;
    
    while (cur >= 0 && fs_nodes[cur].in_use) {
        // Skip root name in stack as we start with /
        if (cur != 0 && strlen(fs_nodes[cur].name) > 0) {
            strcpy(stack[sp++], fs_nodes[cur].name);
        }
        cur = fs_nodes[cur].parent;
        if (sp >= 16) break;
    }
    
    // Build absolute path
    int i = 0;
    buf[i++] = '/';
    for (int s = sp - 1; s >= 0; s--) {
        int slen = strlen(stack[s]);
        if (i + slen >= buf_size - 1) break;
        if (i > 1) buf[i++] = '/';
        int j = 0;
        while (stack[s][j]) buf[i++] = stack[s][j++];
    }
    buf[i] = '\0';
    return i;
}
int vfs_get_abs_path(int node_idx, char* buf, int buf_size) {
    vfs_lock_acquire();
    int r = vfs_get_abs_path_unlocked(node_idx,  buf,  buf_size);
    vfs_lock_release();
    return r;
}

// Cari node berdasarkan path. Return node index atau -1.
static int vfs_get_abs_path_unlocked(int node_idx, char* buf, int buf_size);
static const char* proc_state_str(int s);
static int vfs_find_in_dir_unlocked(const char* name, int dir_node);
static void proc_add(char* buf, int* len, int cap, const char* s);
static void proc_itoa(char* out, int val);

// v38.85: case-insensitive child lookup (existing semantics, extracted so
// the walker and the dynamic /proc synthesizer share one loop).
static int vfs_walk_child(int cur, const char* comp) {
    if (cur < 0 || cur >= MAX_NODES || !fs_nodes[cur].in_use) return -1;
    char lc_name[MAX_FILENAME];
    strtolower(lc_name, comp);
    for (int j = 0; j < MAX_NODES; j++) {
        if (!fs_nodes[j].in_use) continue;
        if (fs_nodes[j].parent != cur) continue;
        char lc_node[MAX_FILENAME];
        strtolower(lc_node, fs_nodes[j].name);
        if (strcmp(lc_node, lc_name) == 0) return j;
    }
    return -1;
}

static int vfs_is_dir_type(fs_type_t t) {
    return t == FS_DIR || t == FS_EXT2_DIR || t == FS_FAT32_DIR || t == FS_RAM_DIR;
}

// v38.85: per-walk dynamic /proc. Two roles:
//   lookup — translate one component under a /proc dir into a node: either a
//            real child, or a synthesized /proc/<pid> node (created on the
//            fly from the live task table, PID stored in data_sector so the
//            node never serves another process's data).
//   probe  — used by create/delete/rename: 1 if a live /proc/<pid> node with
//            this name COULD be synthesized (so creation is refused and
//            deletion of a live pid node finds its target).
static int vfs_proc_lazy_lookup(int cur, const char* comp, int probe) {
    // Only /proc itself synthesizes <pid> children; /proc/self resolves to
    // the CALLING task's own pid dir (v38.85).
    int proc_root = vfs_find_in_dir_unlocked("proc", 0);
    if (proc_root < 0 || cur != proc_root) return -1;

    if (strcmp(comp, "self") == 0) {
        char pn[8];
        int me = get_current_task();
        proc_itoa(pn, me);
        return vfs_proc_lazy_lookup(cur, pn, probe);
    }

    // Pure-digit name => a pid.
    for (const char* c = comp; *c; c++) if (*c < '0' || *c > '9') return -1;
    if (comp[0] == '\0') return -1;
    int pid = 0;
    for (const char* c = comp; *c; c++) {
        pid = pid * 10 + (*c - '0');
        if (pid > 0x7FFF) return -1;   // beyond any legal TID (MAX_TASKS 64)
    }
    if (pid <= 0) return -1;

    // Already a real node with this name? Verify it still points at a live
    // task; a node whose PID died is stale and must not be served (the boot
    // purge removes leftovers, but a kill could race a walk).
    int existing = vfs_find_in_dir_unlocked(comp, cur);        if (existing >= 0) {

        if (fs_nodes[existing].type == FS_DIR || fs_nodes[existing].type == FS_PROC) {
            task_info_t ti;
            int ok = get_task_info(fs_nodes[existing].data_sector, &ti);
            if (ok) return existing;
        }
        // v38.85.1: a pid-named node with no pid (partial write, older disk)
        // must not shadow synthesis forever — adopt it for this live pid.
        if (fs_nodes[existing].type == FS_DIR || fs_nodes[existing].type == FS_PROC) {
            fs_nodes[existing].data_sector = pid;
            fs_nodes[existing].type = FS_DIR;   // normalize legacy FS_PROC dir
            if (vfs_find_in_dir_unlocked("status", existing) < 0) vfs_create_node("status", FS_PROC, existing);
            if (vfs_find_in_dir_unlocked("cmdline", existing) < 0) vfs_create_node("cmdline", FS_PROC, existing);
            return existing;
        }
        return -1;
    }

    task_info_t ti;
    if (!get_task_info(pid, &ti)) {
        return -1;   // no such live process
    }
    if (probe) return -2;                      // "would exist": caller decides

    // Synthesize: one node per directory (/proc/<pid>), children created
    // on demand. Max size keeps the name unique forever within one boot.
    int dir = vfs_create_node(comp, FS_DIR, cur);
    if (dir < 0) {
        return -1;
    }
    fs_nodes[dir].data_sector = pid;
    if (fs_nodes[dir].size < (int)strlen(comp)) fs_nodes[dir].size = (int)strlen(comp);
    vfs_create_node("status", FS_PROC, dir);
    vfs_create_node("cmdline", FS_PROC, dir);
    return dir;
}

// v38.85: the path walker. Iterative (no per-component recursion → no stack
// growth), with an 8-hop ELOOP budget for symlinks. nofollow_last controls
// the FINAL component only (POSIX lstat/unlink/rename semantics):
//   0 = follow (normal open/stat), 1 = no-follow (readlink/delete/rename).
static int vfs_walk_path(const char* path, int nofollow_last) {
    if (!path || path[0] == '\0') return get_current_dir();

    char resolved[MAX_PATH];
    vfs_resolve_path(path, resolved, MAX_PATH);
    if (strcmp(resolved, "/") == 0) return 0;

    int cur = 0;
    int hops = 0;
    // Each restart consumes one path from the front; VFS_SYMLINK_HOPS_MAX
    // restarts bounds total symlink traversals.
    for (int restart = 0; restart <= VFS_SYMLINK_HOPS_MAX; restart++) {
        char comps[MAX_PATH/2][MAX_FILENAME];
        int ncomp = split_path(resolved, comps);
        if (ncomp < 0) return -1;
        if (ncomp == 0) return 0;

        for (int i = 0; i < ncomp; i++) {
            int nxt = vfs_walk_child(cur, comps[i]);
            if (nxt < 0) {
                // Dynamic /proc: /proc/<pid>[/status|/cmdline] is synthesized
                // from the live task table when the name is a live pid.
                if (vfs_is_dir_type(fs_nodes[cur].type) &&
                    strcmp(fs_nodes[cur].name, "proc") == 0 && fs_nodes[cur].parent == 0) {
                    nxt = vfs_proc_lazy_lookup(cur, comps[i], 0);
                    if (nxt >= 0 && i < ncomp - 1) {
                        // <pid> resolved; child file must exist as a real node
                        int c2 = vfs_walk_child(nxt, comps[i + 1]);
                        if (c2 < 0 || i + 1 != ncomp - 1) return -1;
                        nxt = c2;
                        i++;   // consumed the child component too
                    }
                } else {
                    // Existing pid dir: descend to its child file here too.
                    if (fs_nodes[cur].type == FS_PROC && fs_nodes[cur].data_sector > 0 &&
                        i < ncomp - 1) {
                        int c2 = vfs_walk_child(cur, comps[i + 1]);
                        if (c2 < 0 || i + 1 != ncomp - 1) return -1;
                        nxt = c2;
                        i++;
                    }
                }
                if (nxt < 0) return -1;
            }
            int last = (i == ncomp - 1);
            if (last && nofollow_last) { cur = nxt; return cur; }
            if (fs_nodes[nxt].type == FS_SYMLINK) {
                if (++hops > VFS_SYMLINK_HOPS_MAX) return -2;   // ELOOP
                const char* tgt = fs_nodes[nxt].pad;
                if (!tgt[0]) return -1;
                if (tgt[0] == '/') {
                    int n = 0;
                    while (tgt[n] && n < MAX_PATH - 1) { resolved[n] = tgt[n]; n++; }
                    resolved[n] = '\0';
                } else {
                    // Relative: rebuild against the LINK'S directory.
                    char ap[MAX_PATH];
                    if (vfs_get_abs_path_unlocked(fs_nodes[nxt].parent, ap, MAX_PATH) != 0) return -1;
                    int n = 0;
                    int alen = (int)strlen(ap);
                    if (alen >= MAX_PATH - 2) return -1;
                    for (; n < alen; n++) resolved[n] = ap[n];
                    if (!(alen == 1 && ap[0] == '/')) resolved[n++] = '/';
                    int m = 0;
                    while (tgt[m] && n < MAX_PATH - 1) resolved[n++] = tgt[m++];
                    resolved[n] = '\0';
                }
                cur = 0;
                goto next_restart;   // re-split the rebuilt path
            }
            cur = nxt;
        }
        return cur;
    next_restart:;
    }
    return -2;
}

static int vfs_get_node_unlocked(const char* path) {
    return vfs_walk_path(path, 0);
}
// No-follow lookup for the FINAL component (readlink/delete/rename base).
int vfs_get_node_nofollow(const char* path) {
    vfs_lock_acquire();
    int r = vfs_walk_path(path, 1);
    vfs_lock_release();
    return r;
}
int vfs_get_node(const char* path) {
    vfs_lock_acquire();
    int r = vfs_get_node_unlocked(path);
    vfs_lock_release();
    return r;
}

// Cari di dalam satu directory
static int vfs_find_in_dir_unlocked(const char* name, int dir_node) {
    if (dir_node < 0 || dir_node >= MAX_NODES) return -1;
    if (!fs_nodes[dir_node].in_use || (fs_nodes[dir_node].type != FS_DIR &&
        fs_nodes[dir_node].type != FS_EXT2_DIR && fs_nodes[dir_node].type != FS_FAT32_DIR &&
        fs_nodes[dir_node].type != FS_RAM_DIR)) return -1;
    
    char lc_name[MAX_FILENAME];
    strtolower(lc_name, name);
    
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use) continue;
        if (fs_nodes[i].parent != dir_node) continue;
        
        char lc_node[MAX_FILENAME];
        strtolower(lc_node, fs_nodes[i].name);
        if (strcmp(lc_node, lc_name) == 0) return i;
    }
    return -1;
}
int vfs_find_in_dir(const char* name, int dir_node) {
    vfs_lock_acquire();
    int r = vfs_find_in_dir_unlocked(name,  dir_node);
    vfs_lock_release();
    return r;
}

// --- Create / Delete Nodes ---

static int vfs_create_node_unlocked(const char* name, fs_type_t type, int parent) {
    // Validate parent
    if (parent < 0 || parent >= MAX_NODES) return -1;
    if (!fs_nodes[parent].in_use || (fs_nodes[parent].type != FS_DIR &&
        fs_nodes[parent].type != FS_EXT2_DIR && fs_nodes[parent].type != FS_FAT32_DIR &&
        fs_nodes[parent].type != FS_RAM_DIR)) return -1;
    if (!name || name[0] == '\0') return -1;
    
    // Check name exists in parent
    if (vfs_find_in_dir(name, parent) >= 0) return -2;
    
    // Find free slot
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use) {
            if (!copy_node_name(fs_nodes[i].name, name)) return -1;
            fs_nodes[i].type = type;
            fs_nodes[i].parent = parent;
            fs_nodes[i].size = 0;
            fs_nodes[i].data_sector = 0;
            fs_nodes[i].in_use = 1;
            // Ownership & default mode (v38.23): the creating task owns the
            // node; kernel-created nodes (seeding) get uid 0 (root). Directories
            // default to 0755 (rwxr-xr-x), files to 0644 (rw-r--r--). One
            // deliberate exception: directories created BY ROOT get 0777
            // (rwxrwxrwx) — the seeded tree (/ , /home, /dev, /proc, /apps) is
            // root-owned, and Ring 3 apps legitimately create files there
            // (notepad, iobench, explorer write into cwd). Owner-write would
            // lock the single user out of their own OS; 0777 keeps the
            // permission demo honest (files still enforce ownership).
            {
                extern int get_current_task(void);
                extern int task_get_uid(int);
                int ctask = get_current_task();
                int cuid = (ctask >= 0) ? task_get_uid(ctask) : ROOT_UID;
                fs_nodes[i].uid = (uint16_t)cuid;
                fs_nodes[i].gid = 0;
                if (type == FS_DIR || type == FS_EXT2_DIR || type == FS_FAT32_DIR ||
                    type == FS_RAM_DIR) {
                    if (cuid == ROOT_UID) {
                        fs_nodes[i].mode = 0x1FF;  // 0777: kernel dirs are shared
                    } else {
                        fs_nodes[i].mode = (S_IRUSR|S_IWUSR|S_IXUSR|S_IRGRP|S_IXGRP|S_IROTH|S_IXOTH); // 0755
                    }
                } else {
                    fs_nodes[i].mode = (S_IRUSR|S_IWUSR|S_IRGRP|S_IROTH);  // 0644
                }
            }
            // The slot may previously have held a deleted file with a stale
            // cache entry — never let a new node serve another node's bytes.
            pcache_invalidate(i);
            // New object under an ext2 directory: create it on the real
            // filesystem. Populate passes FS_EXT2_* types for objects that
            // already exist on disk, so those bypass this hook.
            if (fs_nodes[parent].type == FS_EXT2_DIR &&
                (type == FS_DIR || type == FS_FILE)) {
                if (mount_select_for_node(parent) != 0) {
                    write_serial_string("VFS: ext2 volume select failed\n");
                    fs_nodes[i].in_use = 0;
                    return -1;
                }
                uint8_t ft = (type == FS_DIR) ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
                uint32_t einode = ext2_create_entry(fs_nodes[parent].ext2_inode, name, ft);
                if (!einode) {
                    write_serial_string("VFS: ext2 create entry failed\n");
                    fs_nodes[i].in_use = 0;
                    return -1;
                }
                fs_nodes[i].type = (type == FS_DIR) ? FS_EXT2_DIR : FS_EXT2_FILE;
                fs_nodes[i].ext2_inode = einode;
                fs_nodes[i].size = (int)ext2_inode_size(einode);
            }
            // New object under a FAT32 directory: create the real dirent.
            if (fs_nodes[parent].type == FS_FAT32_DIR &&
                (type == FS_DIR || type == FS_FILE)) {
                if (mount_select_for_node(parent) != 0) {
                    write_serial_string("VFS: fat32 volume select failed\n");
                    fs_nodes[i].in_use = 0;
                    return -1;
                }
                extern uint32_t fat32_create_entry(uint32_t parent_cluster,
                                                   const char* name, int is_dir);
                int is_dir = (type == FS_DIR);
                uint32_t fcluster = fat32_create_entry(
                    (uint32_t)fs_nodes[parent].data_sector, name, is_dir);
                if (!fcluster) {
                    write_serial_string("VFS: fat32 create entry failed\n");
                    fs_nodes[i].in_use = 0;
                    return -1;
                }
                fs_nodes[i].type = is_dir ? FS_FAT32_DIR : FS_FAT32_FILE;
                fs_nodes[i].data_sector = (int)fcluster;
            }
            // New object under a tmpfs directory: the request type only
            // carries intent (FS_DIR/FS_FILE); the RAM backend is what the
            // parent directory provides. Rename to the RAM types here.
            if (fs_nodes[parent].type == FS_RAM_DIR &&
                (type == FS_DIR || type == FS_FILE)) {
                fs_nodes[i].type = (type == FS_DIR) ? FS_RAM_DIR : FS_RAM_FILE;
            }
            // Runtime creates persist immediately; seeding-time creates are
            // flushed once by vfs_init()'s final vfs_save() (see vfs_seeding).
            if (!vfs_seeding) vfs_save();
            return i;
        }
    }
    
    // Debug info to serial port
    extern void write_serial_string(const char*);
    write_serial_string("VFS: FAILED to create node. Node table full or Root missing.\n");
    
    return -1; // Full
}
int vfs_create_node(const char* name, fs_type_t type, int parent) {
    vfs_lock_acquire();
    int r = vfs_create_node_unlocked(name,  type,  parent);
    vfs_lock_release();
    return r;
}

static int vfs_mkdir_unlocked(const char* path) {
    // Find parent directory
    char parent_path[MAX_PATH];
    char dirname[MAX_FILENAME];
    
    if (vfs_get_parent(path, parent_path, MAX_PATH) < 0) {
        return -1;
    }
    
    // Extract directory name (last component of path)
    int len = strlen(path);
    int i = len - 1;
    while (i >= 0 && path[i] == '/') i--;
    int end = i;
    while (i >= 0 && path[i] != '/') i--;
    int start = i + 1;
    int j;
    for (j = 0; j < end - start + 1 && j < MAX_FILENAME - 1; j++) {
        dirname[j] = path[start + j];
    }
    dirname[j] = '\0';
    
    int parent = vfs_get_node(parent_path);
    if (parent < 0) return -1;
    
    return vfs_create_node(dirname, FS_DIR, parent);
}
int vfs_mkdir(const char* path) {
    vfs_lock_acquire();
    int r = vfs_mkdir_unlocked(path);
    vfs_lock_release();
    return r;
}

static int vfs_create_file_unlocked(const char* path) {
    char parent_path[MAX_PATH];
    char filename[MAX_FILENAME];
    
    if (vfs_get_parent(path, parent_path, MAX_PATH) < 0) return -1;
    
    int len = strlen(path);
    int i = len - 1;
    while (i >= 0 && path[i] == '/') i--;
    int end = i;
    while (i >= 0 && path[i] != '/') i--;
    int start = i + 1;
    int j;
    for (j = 0; j < end - start + 1 && j < MAX_FILENAME - 1; j++) {
        filename[j] = path[start + j];
    }
    filename[j] = '\0';
    
    int parent = vfs_get_node(parent_path);
    if (parent < 0) return -1;
    
    return vfs_create_node(filename, FS_FILE, parent);
}
int vfs_create_file(const char* path) {
    vfs_lock_acquire();
    int r = vfs_create_file_unlocked(path);
    vfs_lock_release();
    return r;
}

// --- Symlinks (v38.85) ---

int vfs_symlink(const char* target, const char* linkpath) {
    if (!target || !linkpath) return -1;
    int tlen = (int)strlen(target);
    if (tlen <= 0 || tlen >= VFS_SYMLINK_MAX) return -1;

    vfs_lock_acquire();
    // Parent of the link (no-follow on the way: creating "a/b" where a is a
    // symlink to a dir is ALLOWED — only the final component must not exist).
    char resolved[MAX_PATH];
    vfs_resolve_path(linkpath, resolved, MAX_PATH);
    char comps[MAX_PATH/2][MAX_FILENAME];
    int ncomp = split_path(resolved, comps);
    if (ncomp <= 0) { vfs_lock_release(); return -1; }
    int cur = 0;
    for (int i = 0; i < ncomp - 1; i++) {
        int nxt = vfs_walk_child(cur, comps[i]);
        if (nxt < 0) { vfs_lock_release(); return -1; }
        if (!vfs_is_dir_type(fs_nodes[nxt].type)) { vfs_lock_release(); return -1; }
        cur = nxt;
    }
    const char* lname = comps[ncomp - 1];
    if (vfs_find_in_dir_unlocked(lname, cur) >= 0 ||
        vfs_proc_lazy_lookup(cur, lname, 1) == -2) {
        vfs_lock_release();
        return -2;   // link name already exists (real or live /proc/<pid>)
    }
    int n = vfs_create_node(lname, FS_SYMLINK, cur);
    if (n >= 0) {
        int k = 0;
        for (; k < tlen; k++) fs_nodes[n].pad[k] = target[k];
        fs_nodes[n].pad[k] = '\0';
    }
    vfs_lock_release();
    return n;
}

int vfs_readlink(const char* path, char* buf, int size) {
    if (!buf || size <= 0) return -1;
    vfs_lock_acquire();
    int n = vfs_walk_path(path, 1);   // no-follow the final component
    if (n < 0 || fs_nodes[n].type != FS_SYMLINK) { vfs_lock_release(); return -1; }
    int tlen = 0;
    while (fs_nodes[n].pad[tlen] && tlen < VFS_SYMLINK_MAX) tlen++;
    if (tlen > size) tlen = size;
    for (int i = 0; i < tlen; i++) buf[i] = fs_nodes[n].pad[i];
    vfs_lock_release();
    return tlen;
}

// ============================================================
// v38.86: hard links + stat/lstat
// ============================================================

// How many in-use nodes are aliases of `node` (same data_sector). For
// non-FS_FILE nodes the answer is always 1 — hard links only exist for
// plain VFS files.
static int vfs_count_aliases_unlocked(int node) {
    if (node < 0 || node >= MAX_NODES || !fs_nodes[node].in_use) return 0;
    if (fs_nodes[node].type != FS_FILE) return 1;
    int ds = fs_nodes[node].data_sector;
    if (ds <= 0) return 1;   // empty file: sector-less, aliases meaningless
    int count = 0;
    for (int i = 0; i < MAX_NODES; i++) {
        if (fs_nodes[i].in_use && fs_nodes[i].type == FS_FILE &&
            fs_nodes[i].data_sector == ds) count++;
    }
    return count;
}

// After any write that changes size or relocates data_sector, bring every
// alias in line: same size, same data_sector, cache dropped (the write path
// re-inserts its own node's copy). Without this, `echo x >> b` through one
// name of a hard-linked pair would leave the other name with the stale size.
static void vfs_sync_aliases_unlocked(int node) {
    if (node < 0 || node >= MAX_NODES) return;
    if (fs_nodes[node].type != FS_FILE) return;
    int ds = fs_nodes[node].data_sector;
    int sz = fs_nodes[node].size;
    for (int i = 0; i < MAX_NODES; i++) {
        if (i == node) continue;
        if (!fs_nodes[i].in_use || fs_nodes[i].type != FS_FILE) continue;
        if (ds > 0 && fs_nodes[i].data_sector == ds) {
            if (fs_nodes[i].size != sz) fs_nodes[i].size = sz;
            pcache_invalidate(i);
        }
    }
}

int vfs_hardlink_as(const char* existing_path, const char* new_path, int acting_uid) {
    if (!existing_path || !new_path) return -1;
    vfs_lock_acquire();
    // POSIX link(): follow the existing path fully; refuse the final
    // component of new_path (it must not exist — EEXIST).
    int src = vfs_walk_path(existing_path, 0);
    if (src < 0) { vfs_lock_release(); return -1; }
    // Only plain VFS files: symlinks/dirs/proc/dev have their own semantics.
    if (fs_nodes[src].type != FS_FILE) { vfs_lock_release(); return -3; }
    if (fs_nodes[src].data_sector <= 0) { vfs_lock_release(); return -4; } // nothing to share yet

    // Authorization (Batch A / C4): without these guards a user could
    // hard-link /etc/passwd into a directory they control and rewrite the
    // account database through the alias (the old alias was created
    // creator-owned 0644, so the caller could write it). POSIX
    // protected_hardlinks semantics: non-root may only link files it owns;
    // /etc/passwd additionally stays out of reach even for a
    // (hypothetical) non-root owner.
    if (acting_uid != ROOT_UID) {
        if (fs_nodes[src].uid != (uint16_t)acting_uid) { vfs_lock_release(); return -8; }
        char ap[MAX_PATH];
        if (vfs_get_abs_path(src, ap, MAX_PATH) == 0 &&
            strcmp(ap, PASSWD_PROTECT_PATH) == 0) { vfs_lock_release(); return -8; }
    }

    char resolved[MAX_PATH];
    vfs_resolve_path(new_path, resolved, MAX_PATH);
    char comps[MAX_PATH/2][MAX_FILENAME];
    int ncomp = split_path(resolved, comps);
    if (ncomp <= 0) { vfs_lock_release(); return -1; }
    int cur = 0;
    for (int i = 0; i < ncomp - 1; i++) {
        int nxt = vfs_walk_child(cur, comps[i]);
        if (nxt < 0) { vfs_lock_release(); return -1; }
        if (!vfs_is_dir_type(fs_nodes[nxt].type)) { vfs_lock_release(); return -1; }
        cur = nxt;
    }
    const char* lname = comps[ncomp - 1];
    if (vfs_find_in_dir_unlocked(lname, cur) >= 0 ||
        vfs_proc_lazy_lookup(cur, lname, 1) == -2) {
        vfs_lock_release();
        return -2;   // new name already exists
    }
    // Cross-backend link is meaningless: data_sector is per-backend space.
    // Both ends must be plain VFS (drive-0 ATA) files, so just check types.
    int n = vfs_create_node(lname, FS_FILE, cur);
    if (n < 0) { vfs_lock_release(); return -1; }
    // Alias the storage: share the sector span, the size, AND the
    // ownership/mode — a hard link is the same inode under another name, so
    // the alias must never end up more permissive than its source.
    fs_nodes[n].data_sector = fs_nodes[src].data_sector;
    fs_nodes[n].size = fs_nodes[src].size;
    fs_nodes[n].uid = fs_nodes[src].uid;
    fs_nodes[n].gid = fs_nodes[src].gid;
    fs_nodes[n].mode = fs_nodes[src].mode;
    vfs_save();
    vfs_lock_release();
    return 0;
}

int vfs_hardlink(const char* existing_path, const char* new_path) {
    // Legacy entry point: acts as the logged-in user (uid 1000), which is
    // what shell builtins executing on a user's behalf mean. Kernel-internal
    // or root-authorized callers use vfs_hardlink_as().
    return vfs_hardlink_as(existing_path, new_path, USER_UID);
}

// Shared body: fill stat_k_t from a node index.
static void vfs_stat_fill_unlocked(int node, vfs_stat_t* st) {
    st->size = fs_nodes[node].size;
    st->type = (int)fs_nodes[node].type;
    st->node_idx = node;
    st->parent = fs_nodes[node].parent;
    st->data_sector = fs_nodes[node].data_sector;
    st->nlink = vfs_count_aliases_unlocked(node);
    int i = 0;
    for (; i < 31 && fs_nodes[node].name[i]; i++) st->name[i] = fs_nodes[node].name[i];
    st->name[i] = '\0';
    st->mode = fs_nodes[node].mode;
    st->uid = fs_nodes[node].uid;
    st->gid = fs_nodes[node].gid;
}

int vfs_stat_follow(const char* path, vfs_stat_t* st) {
    if (!path || !st) return -1;
    vfs_lock_acquire();
    int n = vfs_walk_path(path, 0);   // follow final symlink
    if (n < 0) { vfs_lock_release(); return -1; }
    vfs_stat_fill_unlocked(n, st);
    vfs_lock_release();
    return 0;
}

int vfs_stat_nofollow(const char* path, vfs_stat_t* st) {
    if (!path || !st) return -1;
    vfs_lock_acquire();
    int n = vfs_walk_path(path, 1);   // report the link itself
    if (n < 0) { vfs_lock_release(); return -1; }
    vfs_stat_fill_unlocked(n, st);
    vfs_lock_release();
    return 0;
}

int vfs_nlink(const char* path, int follow) {
    if (!path) return -1;
    vfs_lock_acquire();
    int n = vfs_walk_path(path, follow ? 0 : 1);
    if (n < 0) { vfs_lock_release(); return -1; }
    int c = vfs_count_aliases_unlocked(n);
    vfs_lock_release();
    return c;
}

// Remove the on-disk ext2 object behind a VFS node (if any). Must run while
// the node is still in_use so parent/name lookups stay valid.
static void vfs_remove_ext2_entry(int node) {
    if (node < 0 || node >= MAX_NODES) return;
    if (fs_nodes[node].type != FS_EXT2_FILE && fs_nodes[node].type != FS_EXT2_DIR) return;
    if (!fs_nodes[node].ext2_inode) return;
    int p = fs_nodes[node].parent;
    if (p < 0 || p >= MAX_NODES) return;
    if (fs_nodes[p].type != FS_EXT2_DIR) return;
    if (mount_select_for_node(p) != 0) return;
    ext2_remove_entry(fs_nodes[p].ext2_inode, fs_nodes[node].name);
}

// Remove the on-disk FAT32 dirent behind a VFS node (if any).
static void vfs_remove_fat32_entry(int node) {
    if (node < 0 || node >= MAX_NODES) return;
    if (fs_nodes[node].type != FS_FAT32_FILE && fs_nodes[node].type != FS_FAT32_DIR) return;
    int p = fs_nodes[node].parent;
    if (p < 0 || p >= MAX_NODES) return;
    if (fs_nodes[p].type != FS_FAT32_DIR) return;
    if (mount_select_for_node(p) != 0) return;
    extern int fat32_remove_entry(uint32_t parent_cluster, const char* name);
    fat32_remove_entry((uint32_t)fs_nodes[p].data_sector, fs_nodes[node].name);
}

static int vfs_delete_node_unlocked(const char* path, int acting_uid) {
    // No-follow: deleting a symlink removes the LINK, never its target
    // (POSIX unlink). vfs_get_node() would traverse the link first.
    int node = vfs_get_node_nofollow(path);
    if (node < 0) return -1;
    if (node == 0) return -3; // Cannot delete root
    if (fs_nodes[node].type == FS_PROC) return -7; // virtual, cannot delete
    if (fs_nodes[node].type == FS_DIR && fs_nodes[node].parent == 0 &&
        strcmp(fs_nodes[node].name, "proc") == 0) return -7;
    // v38.96: the tmpfs mount point is permanent too (its CONTENT comes and
    // goes with the boot; the directory itself must survive reboots).
    if (fs_nodes[node].type == FS_RAM_DIR && fs_nodes[node].parent == 0 &&
        strcmp(fs_nodes[node].name, "tmp") == 0) return -7;
    // v38.85: /proc/<pid> dirs are FS_DIR — block removing them (or anything
    // named like a pid directly under /proc) even though the type check above
    // no longer catches them.
    if (fs_nodes[node].type == FS_DIR) {
        int pp = fs_nodes[node].parent;
        if (pp > 0 && fs_nodes[pp].in_use && fs_nodes[pp].parent == 0 &&
            strcmp(fs_nodes[pp].name, "proc") == 0) {
            const char* nm = fs_nodes[node].name;
            int digits = (nm[0] != '\0');
            for (const char* c = nm; *c; c++) if (*c < '0' || *c > '9') { digits = 0; break; }
            if (digits) return -7;
        }
    }

    // Protected system files (v38.53 auth-bypass fix): /etc/passwd must not
    // be removable by non-root. Deleting it re-arms the PASSWD_DEFAULT login
    // fallback, and the file's own 0644 mode cannot help because the delete
    // decision rides on the PARENT directory's write bit — root-owned dirs
    // are deliberately 0777 in this single-user OS. Kernel-internal callers
    // pass ROOT_UID; user-originated paths pass USER_UID / the caller's uid.
    if (acting_uid != ROOT_UID) {
        char ap[MAX_PATH];
        if (vfs_get_abs_path(node, ap, MAX_PATH) == 0 &&
            strcmp(ap, PASSWD_PROTECT_PATH) == 0) {
            write_serial_string("[VFS] delete denied (protected): ");
            write_serial_string(ap);
            write_serial_string("\n");
            return -8;
        }
    }

    // Refuse to delete while any open fd references the node: its slot would
    // be reused by the next create, and reads/writes on the stale fd would
    // silently hit an unrelated file.
    for (int i = 0; i < MAX_GLOBAL_FDS; i++) {
        if (global_fds[i].in_use && global_fds[i].type == FD_TYPE_FILE &&
            global_fds[i].vfs_node == node) {
            return -6;
        }
    }
    
    // Recursively delete children if directory (handle nested dirs)
    if (fs_nodes[node].type == FS_DIR || fs_nodes[node].type == FS_EXT2_DIR ||
        fs_nodes[node].type == FS_FAT32_DIR) {
        // Delete deepest children first (multiple passes needed for nesting)
        int deleted;
        do {
            deleted = 0;
            for (int i = 0; i < MAX_NODES; i++) {
                if (!fs_nodes[i].in_use) continue;
                // Check if this node is a descendant of target
                int p = fs_nodes[i].parent;
                int is_descendant = 0;
                int hops = 0;
                while (p >= 0 && hops++ < MAX_NODES) {
                    if (p == node) { is_descendant = 1; break; }
                    if (!fs_nodes[p].in_use) break;
                    p = fs_nodes[p].parent;
                }
                if (is_descendant) {
                    // Protected file check for every descendant (v38.53 deep-delete fix):
                    // deleting /etc must not silently remove /etc/passwd via recursion.
                    if (acting_uid != ROOT_UID) {
                        char ap2[MAX_PATH];
                        if (vfs_get_abs_path(i, ap2, MAX_PATH) == 0 &&
                            strcmp(ap2, PASSWD_PROTECT_PATH) == 0) {
                            return -8;
                        }
                    }
                    // Only delete if this node has no children itself
                    int has_children = 0;
                    for (int j = 0; j < MAX_NODES; j++) {
                        if (fs_nodes[j].in_use && fs_nodes[j].parent == i) {
                            has_children = 1;
                            break;
                        }
                    }
                    if (!has_children) {
                        vfs_remove_ext2_entry(i);
                        vfs_remove_fat32_entry(i);
                        pcache_invalidate(i);
                        tmpfs_free_node(i);   // v38.96: RAM content dies too
                        fs_nodes[i].in_use = 0;
                        fs_nodes[i].size = 0;
                        fs_nodes[i].data_sector = 0;
                        deleted = 1;
                    }
                }
            }
        } while (deleted);
    }
    
    vfs_remove_ext2_entry(node);
    vfs_remove_fat32_entry(node);
    pcache_invalidate(node);
    tmpfs_free_node(node);   // v38.96: RAM content dies with the node
    fs_nodes[node].in_use = 0;
    fs_nodes[node].size = 0;
    fs_nodes[node].data_sector = 0;
    vfs_save();
    return 0;
}
int vfs_delete_node(const char* path) {
    // Legacy entry point: acts as the logged-in user (uid 1000), which is
    // what shell builtins executing on a user's behalf mean. Kernel-internal
    // or root-authorized callers use vfs_delete_node_as().
    return vfs_delete_node_as(path, USER_UID);
}

int vfs_delete_node_as(const char* path, int acting_uid) {
    vfs_lock_acquire();
    int r = vfs_delete_node_unlocked(path, acting_uid);
    vfs_lock_release();
    return r;
}

// --- Read / Write File Data ---

// Data layout per file di ATA:
//   data_sector menyimpan start sector untuk data file ini.
//   Data disimpan sebagai array sektor kontigu.
//   Untuk file kecil (< 512 bytes), cukup 1 sektor.
//   Sektor terakhir berisi data file (tidak harus full 512 bytes).

static int vfs_rename_unlocked(const char* old_path, const char* new_path,
                               int acting_uid) {
    // Rename the LINK for symlinks (renaming through to the target would
    // strand the link path on a dangling name). Rename the node itself.
    int node = vfs_get_node_nofollow(old_path);
    if (node < 0) return -1;
    if (node == 0) return -3; // Cannot rename root

    // Protected system files (v38.53): renaming /etc/passwd (as source or as
    // overwrite target) is equivalent to deleting it — see the delete guard.
    if (acting_uid != ROOT_UID) {
        char ap[MAX_PATH];
        if (vfs_get_abs_path(node, ap, MAX_PATH) == 0 &&
            strcmp(ap, PASSWD_PROTECT_PATH) == 0) return -8;
    }
    
    char new_parent_path[MAX_PATH];
    char new_filename[MAX_FILENAME];
    
    if (vfs_get_parent(new_path, new_parent_path, MAX_PATH) < 0) return -1;
    
    int len = strlen(new_path);
    int i = len - 1;
    while (i >= 0 && new_path[i] == '/') i--;
    int end = i;
    while (i >= 0 && new_path[i] != '/') i--;
    int start = i + 1;
    int j;
    for (j = 0; j < end - start + 1 && j < MAX_FILENAME - 1; j++) {
        new_filename[j] = new_path[start + j];
    }
    new_filename[j] = '\0';
    
    int new_parent = vfs_get_node(new_parent_path);
    if (new_parent < 0) return -1;
    
    // Prevent directory cycles: moving a node under itself or under one of its
    // own descendants would make it unreachable and duplicate the whole subtree
    // in listings. Walk the parent chain of new_parent.
    if (new_parent == node) return -4;
    int hops = 0;
    for (int p = new_parent; p > 0 && hops++ <= MAX_NODES; p = fs_nodes[p].parent) {
        if (p == node) return -4;
    }
    if (hops > MAX_NODES) return -4;    // parent chain cycle
    
    // Delete existing target if any (same acting uid as the rename itself)
    int existing = vfs_find_in_dir(new_filename, new_parent);
    if (existing >= 0) {
        vfs_delete_node_as(new_path, acting_uid);
    }
    
    // Ext2-backed node: rename the on-disk entry too. Only same-directory
    // renames are supported (ext2_rename_entry unlinks + re-adds in one dir);
    // cross-dir moves or ext2<->native moves are rejected.
    int is_ext2 = (fs_nodes[node].type == FS_EXT2_FILE || fs_nodes[node].type == FS_EXT2_DIR);
    if (is_ext2) {
        int old_p = fs_nodes[node].parent;
        if (old_p != new_parent || fs_nodes[old_p].type != FS_EXT2_DIR) {
            return -5; // cross-directory / cross-filesystem rename not supported
        }
        if (mount_select_for_node(old_p) != 0) return -5;
        if (ext2_rename_entry(fs_nodes[old_p].ext2_inode, fs_nodes[node].name,
                              new_filename, fs_nodes[node].ext2_inode) != 0) {
            return -5;
        }
    }
    // FAT32-backed node: same-directory renames only (mirrors ext2).
    int is_fat32 = (fs_nodes[node].type == FS_FAT32_FILE || fs_nodes[node].type == FS_FAT32_DIR);
    if (is_fat32) {
        int old_p = fs_nodes[node].parent;
        if (old_p != new_parent || fs_nodes[old_p].type != FS_FAT32_DIR) {
            return -5;
        }
        if (mount_select_for_node(old_p) != 0) return -5;
        extern int fat32_rename_entry(uint32_t parent_cluster, const char* old_name,
                                      const char* new_name);
        if (fat32_rename_entry((uint32_t)fs_nodes[old_p].data_sector,
                               fs_nodes[node].name, new_filename) != 0) {
            return -5;
        }
    }
    
    // Move node
    fs_nodes[node].parent = new_parent;
    strncpy(fs_nodes[node].name, new_filename, MAX_FILENAME - 1);
    fs_nodes[node].name[MAX_FILENAME - 1] = '\0';
    
    vfs_save();
    return 0;
}
int vfs_rename(const char* old_path, const char* new_path) {
    // Legacy entry point: acts as the logged-in user (uid 1000) — shell
    // builtins. Root/kernel-internal callers use vfs_rename_as().
    return vfs_rename_as(old_path, new_path, USER_UID);
}

int vfs_rename_as(const char* old_path, const char* new_path, int acting_uid) {
    vfs_lock_acquire();
    int r = vfs_rename_unlocked(old_path, new_path, acting_uid);
    vfs_lock_release();
    return r;
}

// ============================================================
// Virtual /proc filesystem: content generated on the fly at read time.
// ============================================================

// v38.85: per-process /proc/<pid>/{status,cmdline}. The caller resolved the
// path; find the pid dir (its data_sector holds the pid) and decide which
// child file was opened by comparing the node index against the child.
static int vfs_proc_pid_read(int pid_node, int file_node, char* buf, int max_size) {
    int len = 0;
    int pid = fs_nodes[pid_node].data_sector;
    task_info_t ti;
    if (!get_task_info(pid, &ti)) {
        proc_add(buf, &len, max_size, "(no such process)\n");
        if (len < max_size) buf[len] = '\0';
        return len;
    }

    char num[16];
    int status_child = vfs_find_in_dir_unlocked("status", pid_node);
    if (file_node == status_child) {
        proc_add(buf, &len, max_size, "Name:\t");
        proc_add(buf, &len, max_size, ti.name);
        proc_add(buf, &len, max_size, "\nState:\t");
        proc_add(buf, &len, max_size, proc_state_str(ti.state));
        proc_add(buf, &len, max_size, "\nPid:\t");
        proc_itoa(num, ti.id);      proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nPPid:\t");
        proc_itoa(num, task_get_parent(ti.id)); proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nUid:\t");
        proc_itoa(num, task_get_uid(ti.id));    proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nRing:\t");
        proc_itoa(num, ti.ring);    proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nPri:\t");
        proc_itoa(num, ti.priority); proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nPGrp:\t");
        proc_itoa(num, task_get_pgrp(ti.id));   proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nStk%:\t");
        proc_itoa(num, (ti.stack_watermark * 100) / TASK_KSTACK_SIZE);
        proc_add(buf, &len, max_size, num);
        // v38.91: nice + CPU% (scheduler ticks actually consumed, as a share
        // of all ticks since boot — the same definition top(1) approximates).
        proc_add(buf, &len, max_size, "\nNice:\t");
        proc_itoa(num, ti.nice); proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nCPU%:\t");
        {
            extern volatile uint32_t timer_ticks;
            uint32_t now = timer_ticks;
            // 32-bit only: __udivdi3 (64-bit divide) is unavailable in the
            // freestanding link. cpu_ticks <= now always, so clamp first and
            // the multiply stays far from overflowing uint32.
            uint32_t pct;
            if (ti.cpu_ticks == 0 || now == 0)      pct = 0;
            else if (ti.cpu_ticks >= now)           pct = 100;
            else if (ti.cpu_ticks > 42949672u)      pct = 99; // overflow guard
            else                                    pct = (ti.cpu_ticks * 100) / now;
            proc_itoa(num, (int)pct); proc_add(buf, &len, max_size, num);
        }
        proc_add(buf, &len, max_size, "\n");
    } else {
        // cmdline: the image path the process was launched with
        // (launch_arg; fork children inherit the parent's program).
        proc_add(buf, &len, max_size, task_get_launch_arg(ti.id));
        proc_add(buf, &len, max_size, "\n");
    }
    if (len < max_size) buf[len] = '\0';
    return len;
}

// v38.85: drop any /proc/<pid> node left on disk from a previous boot. Only
// flips in_use off (plus its status/cmdline children); no disk writes —
// vfs_init's regular vfs_save() persists the clean table.
static void vfs_proc_purge_stale(void) {
    int proc_root = -1;
    for (int i = 0; i < MAX_NODES; i++) {
        if (fs_nodes[i].in_use && fs_nodes[i].parent == 0 &&
            fs_nodes[i].type == FS_DIR && strcmp(fs_nodes[i].name, "proc") == 0) {
            proc_root = i;
            break;
        }
    }
    if (proc_root < 0) return;
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use || fs_nodes[i].parent != proc_root) continue;
        if (fs_nodes[i].type != FS_DIR && fs_nodes[i].type != FS_PROC) continue;
        // pid dirs are recognizable: digits-only name. A live node carries
        // its pid in data_sector; ds<=0 is a partial/stale remnant — purge it
        // too, otherwise it shadows re-synthesis forever (v38.85.1).
        const char* nm = fs_nodes[i].name;
        int digits = (nm[0] != '\0');
        for (const char* c = nm; *c; c++) if (*c < '0' || *c > '9') { digits = 0; break; }
        if (!digits) continue;
        if (fs_nodes[i].data_sector <= 0) {
            for (int j = 0; j < MAX_NODES; j++) {
                if (fs_nodes[j].in_use && fs_nodes[j].parent == i) fs_nodes[j].in_use = 0;
            }
            fs_nodes[i].in_use = 0;
            write_serial_string("[VFS] purged partial /proc/");
            write_serial_string(nm);
            write_serial_string("\n");
            continue;
        }
        task_info_t ti;
        if (get_task_info(fs_nodes[i].data_sector, &ti)) continue;
        for (int j = 0; j < MAX_NODES; j++) {
            if (fs_nodes[j].in_use && fs_nodes[j].parent == i) fs_nodes[j].in_use = 0;
        }
        fs_nodes[i].in_use = 0;
        write_serial_string("[VFS] purged stale /proc/");
        write_serial_string(nm);
        write_serial_string("\n");
    }
}

static void proc_itoa(char* out, int val) {
    char tmp[16];
    int i = 0;
    if (val == 0) { out[0] = '0'; out[1] = '\0'; return; }
    unsigned int v = (val < 0) ? (unsigned int)(-(long)val) : (unsigned int)val;
    while (v > 0 && i < 15) { tmp[i++] = '0' + (v % 10); v /= 10; }
    int j = 0;
    if (val < 0) out[j++] = '-';
    while (i > 0) out[j++] = tmp[--i];
    out[j] = '\0';
}

static void proc_add(char* buf, int* len, int cap, const char* s) {
    while (*s && *len < cap - 1) buf[(*len)++] = *s++;
}

// Right-align a number into a fixed-width column.
static void proc_field(char* buf, int* len, int cap, int val, int width) {
    char num[16];
    proc_itoa(num, val);
    int pad = width - (int)strlen(num);
    for (int i = 0; i < pad; i++) proc_add(buf, len, cap, " ");
    proc_add(buf, len, cap, num);
}

// Fixed-width (8 chars, space-padded) so the tasks columns stay aligned.
static const char* proc_state_str(int s) {
    switch (s) {
        case TASK_STATE_RUNNING: return "RUNNING";
        case TASK_STATE_READY:   return "READY   ";
        case TASK_STATE_SLEEP:   return "SLEEP   ";
        case TASK_STATE_BLOCKED: return "BLOCKED ";
        case TASK_STATE_ZOMBIE:  return "ZOMBIE  ";
        case TASK_STATE_STOPPED: return "STOPPED ";
        default: return "UNKNOWN ";
    }
}

// Generate the content of a /proc file into buf. Returns the byte count, with
// a NUL appended when there is room (same contract as vfs_read_file).
// v38.91: tunable getters/setters live with their subsystems.
extern int proc_sys_zombie_reap_ms(void);
extern void proc_sys_zombie_reap_ms_set(int);
extern int proc_sys_load_window(void);
extern void proc_sys_load_window_set(int);
extern int proc_sys_futex_sweep_div(void);
extern void proc_sys_futex_sweep_div_set(int);

// ============================================================
// v38.91: /proc/sys — runtime-tunable kernel knobs, Linux-sysctl style.
// Each tunable is a getter/setter pair owned by its subsystem (task.c,
// sync.c). The registry below is the single wiring point: name -> getters,
// min/max for the UI, and the setter. Reads render "<value>\n"; writes take
// an integer. All setters silently reject out-of-range values, so `echo 0 >
// /proc/sys/load_window` cannot wedge the scheduler.
// ============================================================
typedef struct {
    const char* name;
    int (*get)(void);
    void (*set)(int);
    int min;
    int max;
} proc_sys_tun_t;

static const proc_sys_tun_t proc_sys_tunables[] = {
    // name              getter                        setter                        min   max   owner
    { "zombie_reap_ms",  proc_sys_zombie_reap_ms,      proc_sys_zombie_reap_ms_set,  1000, 120000 }, // task.c zombie reaper
    { "load_window",     proc_sys_load_window,         proc_sys_load_window_set,       10, 1000   }, // task.c per-CPU load sample
    { "futex_sweep_div", proc_sys_futex_sweep_div,     proc_sys_futex_sweep_div_set,    1, 50     }, // sync.c timed-futex sweep
};
#define PROC_SYS_N ((int)(sizeof(proc_sys_tunables) / sizeof(proc_sys_tunables[0])))

static const proc_sys_tun_t* proc_sys_find(const char* name) {
    for (int i = 0; i < PROC_SYS_N; i++)
        if (strcmp(name, proc_sys_tunables[i].name) == 0) return &proc_sys_tunables[i];
    return 0;
}

// Render one tunable: "name = value (min..max)\n".
static int proc_sys_render(char* buf, int len, int max_size, const proc_sys_tun_t* t) {
    proc_add(buf, &len, max_size, t->name);
    proc_add(buf, &len, max_size, " = ");
    char num[16];
    proc_itoa(num, t->get());
    proc_add(buf, &len, max_size, num);
    proc_add(buf, &len, max_size, " (min ");
    proc_itoa(num, t->min);
    proc_add(buf, &len, max_size, num);
    proc_add(buf, &len, max_size, "..max ");
    proc_itoa(num, t->max);
    proc_add(buf, &len, max_size, num);
    proc_add(buf, &len, max_size, ")\n");
    return len;
}

// Read handler for /proc/sys/<name> (name==0 renders the index) and for the
// /proc/sys directory listing itself.
static int vfs_proc_sys_read(const char* name, char* buf, int max_size) {
    int len = 0;
    if (!name) {
        proc_add(buf, &len, max_size, "/proc/sys tunables (echo N > file to set):\n");
        for (int i = 0; i < PROC_SYS_N; i++)
            len = proc_sys_render(buf, len, max_size, &proc_sys_tunables[i]);
        return len;
    }
    const proc_sys_tun_t* t = proc_sys_find(name);
    if (!t) { proc_add(buf, &len, max_size, "(unknown tunable)\n"); return len; }
    return proc_sys_render(buf, len, max_size, t);
}

// Write handler: returns bytes consumed on success, -1 on bad value, and
// -100 when `name` is not a /proc/sys node (caller falls through to the
// regular FS_PROC read/write paths).
int vfs_proc_sys_write(const char* name, const char* data, int size) {
    const proc_sys_tun_t* t = proc_sys_find(name);
    if (!t) return -100;
    // Parse leading integer (atoi stops at the first non-digit; 'echo 20 >'
    // arrives without the newline through sys_write, but be lenient anyway).
    int v = atoi(data);
    if (v < t->min || v > t->max) return -1;
    t->set(v);
    return size;
}

// Seed /proc/sys with the tunable directory + one FS_PROC node per knob.
// Idempotent like every other seed: get_node first, create only what's
// missing — upgraded disks gain new knobs without a rebuild.
void vfs_proc_sys_seed(int proc_node) {
    if (proc_node < 0) return;
    int sys_node = vfs_get_node("/proc/sys");
    if (sys_node < 0) sys_node = vfs_create_node("sys", FS_DIR, proc_node);
    if (sys_node < 0) return;
    if (vfs_get_node("/proc/sys/all") < 0)
        vfs_create_node("all", FS_PROC, sys_node);
    for (int i = 0; i < PROC_SYS_N; i++) {
        char p[64];
        int k = 0;
        const char* pre = "/proc/sys/";
        while (pre[k]) { p[k] = pre[k]; k++; }
        const char* nm = proc_sys_tunables[i].name;
        for (int m = 0; nm[m] && k < 63; m++) p[k++] = nm[m];
        p[k] = '\0';
        if (vfs_get_node(p) < 0)
            vfs_create_node(proc_sys_tunables[i].name, FS_PROC, sys_node);
    }
}

static int vfs_proc_read(const char* name, char* buf, int max_size) {
    int len = 0;

    if (strcmp(name, "tasks") == 0) {
        // STK% = peak kernel-stack bytes used / TASK_KSTACK_SIZE. 100% means
        // the task has come within a push of its guard page (overflow = panic).
        proc_add(buf, &len, max_size, "  PID STATE    RING PRI  PGRP SESS STK% NAME\n");
        task_info_t info;
        int tid = -1;
        while ((tid = task_enum(tid, &info)) >= 0) {
            proc_field(buf, &len, max_size, info.id, 4);
            proc_add(buf, &len, max_size, "  ");
            proc_add(buf, &len, max_size, proc_state_str(info.state));
            proc_add(buf, &len, max_size, "  ");
            proc_field(buf, &len, max_size, info.ring, 3);
            proc_add(buf, &len, max_size, "  ");
            proc_field(buf, &len, max_size, info.priority, 3);
            proc_add(buf, &len, max_size, "  ");
            proc_field(buf, &len, max_size, task_get_pgrp(info.id), 4);
            proc_add(buf, &len, max_size, "  ");
            proc_field(buf, &len, max_size, task_get_session(info.id), 4);
            proc_add(buf, &len, max_size, "  ");
            proc_field(buf, &len, max_size,
                       (info.stack_watermark * 100) / TASK_KSTACK_SIZE, 4);
            proc_add(buf, &len, max_size, "  ");
            const char* nm = task_get_launch_arg(info.id);
            if (nm[0] == '\0') proc_add(buf, &len, max_size, "kernel");
            else proc_add(buf, &len, max_size, nm);
            proc_add(buf, &len, max_size, "\n");
        }
        if (len == 0) proc_add(buf, &len, max_size, "  (no tasks)\n");
    } else if (strcmp(name, "meminfo") == 0) {
        // Numbers must go through the capped proc_add too: max_size comes
        // straight from the caller (an app can read() with a small buffer),
        // so writing proc_itoa directly into buf would overflow it.
        char num[16];
        proc_add(buf, &len, max_size, "MemTotal: ");
        proc_itoa(num, get_total_memory() / 1024);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " KB\nMemFree:  ");
        proc_itoa(num, get_free_memory() / 1024);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " KB\nMemUsed:  ");
        proc_itoa(num, get_used_memory() / 1024);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " KB\n");
        // Kernel heap allocator state (heap hardening v38.4).
        extern void kmalloc_get_stats(kmalloc_stats_t* s);
        kmalloc_stats_t hs;
        kmalloc_get_stats(&hs);
        proc_add(buf, &len, max_size, "HeapUsed: ");
        proc_itoa(num, hs.heap_used);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " B\nHeapAlloc: ");
        proc_itoa(num, hs.allocated);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " B\nHeapFree: ");
        proc_itoa(num, hs.free_bytes);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " B (largest ");
        proc_itoa(num, hs.largest_free);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, ", ");
        proc_itoa(num, hs.free_blocks);
        proc_add(buf, &len, max_size, num);
        // v38.96: tmpfs usage — RAM committed to /tmp file buffers.
        {
            extern uint32_t tmpfs_used_get(void);
            proc_add(buf, &len, max_size, "\nTmpfsUsed: ");
            proc_itoa(num, (int)tmpfs_used_get());
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " B of ");
            proc_itoa(num, VFS_TMPFS_MAX_BYTES);
            proc_add(buf, &len, max_size, " B\n");
        }
        proc_add(buf, &len, max_size, " free)\nHeapBlocks: ");
        proc_itoa(num, hs.blocks);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " live, ");
        proc_itoa(num, hs.allocs);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " allocs, ");
        proc_itoa(num, hs.frees);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " frees\nHeapOOM: ");
        proc_itoa(num, hs.oom_count);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\nHeapCorrupt: ");
        proc_itoa(num, hs.canary_failures);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " canary, ");
        proc_itoa(num, hs.magic_failures);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " magic\n");
        // Physical frame allocator: buddy free lists + per-CPU cache.
        // FrameCached is memory sitting in the per-CPU stock (off the free
        // lists but instantly reusable); FrameHit/FrameBuddy show how much
        // traffic the local cache absorbed without touching vmm_lock.
        {
            frame_alloc_stats_t fs;   // declared in vmm.h, included above
            phys_get_stats(&fs);
            proc_add(buf, &len, max_size, "FrameCached: ");
            proc_itoa(num, (int)fs.cache_frames);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " frames\nFrameHit: ");
            proc_itoa(num, (int)fs.cache_hits);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " cache, ");
            proc_itoa(num, (int)fs.buddy_allocs);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " buddy, ");
            proc_itoa(num, (int)fs.refill_frames);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " refilled\nFrameFree: ");
            proc_itoa(num, (int)fs.cached_frees);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " cached, ");
            proc_itoa(num, (int)fs.spilled_frees);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " spilled, ");
            proc_itoa(num, (int)fs.coalesces);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " coalesced, ");
            proc_itoa(num, (int)fs.oom);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " oom, ");
            proc_itoa(num, (int)fs.overfree);
            proc_add(buf, &len, max_size, num);
            proc_add(buf, &len, max_size, " over-free\n");
        }
    } else if (strcmp(name, "cpuinfo") == 0) {
        char num[16];
        proc_add(buf, &len, max_size, "processor\t: 0\n");
        proc_add(buf, &len, max_size, "vendor_id\t: ");
        proc_add(buf, &len, max_size, cpu_brand);
        proc_add(buf, &len, max_size, "\ncores\t\t: ");
        proc_itoa(num, (int)smp_cpu_count);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\n");
    } else if (strcmp(name, "uptime") == 0) {
        char num[16];
        proc_add(buf, &len, max_size, "up ");
        proc_itoa(num, (int)get_uptime_seconds());
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " seconds\n");
    } else if (strcmp(name, "version") == 0) {
        proc_add(buf, &len, max_size, "MectovOS version ");
        proc_add(buf, &len, max_size, OS_VERSION);
        proc_add(buf, &len, max_size, " (i686, SMP)\n");
    } else if (strcmp(name, "atastats") == 0) {
        // v38.65: ATA multi-sector disk-read command counter + readahead fill
        // counter. The bigread benchmark reads deltas around a read pass to
        // prove the pass was served by the block cache (delta ~0) and that
        // the sequential readahead coalesced a small-demand cold stream into
        // a handful of disk commands (delta <= RA budget) instead of one
        // command per demand.
        extern volatile uint32_t ata_multi_rd_cmds;
        extern volatile uint32_t ata_ra_fills;
        char num[16];
        proc_add(buf, &len, max_size, "ATA_RD_CMDS=");
        proc_itoa(num, (int)ata_multi_rd_cmds);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " RA_FILLS=");
        proc_itoa(num, (int)ata_ra_fills);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, "\n");
    } else if (strcmp(name, "dmesg") == 0) {
        // Kernel message ring buffer: the same text that goes to the serial
        // port, captured in memory by serial.c (klog_putc). Read back the
        // newest bytes, oldest first. /proc/dmesg is capped by the caller's
        // buffer, so a small read returns a prefix — like a real dmesg tail.
        extern int klog_snapshot(char* dst, int max);
        extern int klog_bytes(void);
        int total = klog_bytes();
        char num[16];
        proc_add(buf, &len, max_size, "-- kernel log: ");
        proc_itoa(num, total);
        proc_add(buf, &len, max_size, num);
        proc_add(buf, &len, max_size, " bytes captured (newest "
                                      "KLOG_SIZE preserved) --\n");
        // Snapshot as much as fits after the header. vfs_read_file appends
        // the NUL itself, so leave room for it.
        int room = max_size - len - 1;
        if (room > 0) {
            int n = klog_snapshot(buf + len, room);
            if (n > 0) len += n;
        }
    } else {
        proc_add(buf, &len, max_size, "no such /proc file\n");
    }

    if (len < max_size) buf[len] = '\0';
    return len;
}

// Reads up to max_size bytes and returns the byte count. A NUL terminator is
// appended ONLY when there is room left over — callers such as load_mct_app()
// pass max_size == the exact file size and need every one of those bytes, so
// the data must never be clamped to max_size - 1 to make space for it.
static int vfs_read_file_unlocked(const char* path, char* buf, int max_size) {
    int node = vfs_get_node(path);
    if (node < 0) return -1;
    if (max_size <= 0) return -1;

    if (fs_nodes[node].type == FS_PROC) {
        // v38.85: /proc/<pid>/{status,cmdline} — per-process dynamic nodes.
        // pid dirs carry their pid in data_sector (synthesized at walk time).
        if (fs_nodes[node].data_sector > 0) {
            return vfs_proc_pid_read(node, node, buf, max_size);
        }
        int p = fs_nodes[node].parent;
        if (p > 0 && fs_nodes[p].in_use && fs_nodes[p].data_sector > 0 &&
            (fs_nodes[p].type == FS_DIR || fs_nodes[p].type == FS_PROC)) {
            return vfs_proc_pid_read(p, node, buf, max_size);
        }
        // v38.91: /proc/sys/<tunable> — parent dir is "sys" under /proc.
        // "all" renders the whole index with ranges.
        if (p > 0 && fs_nodes[p].in_use && fs_nodes[p].type == FS_DIR &&
            strcmp(fs_nodes[p].name, "sys") == 0) {
            return vfs_proc_sys_read(
                strcmp(fs_nodes[node].name, "all") == 0 ? 0 : fs_nodes[node].name,
                buf, max_size);
        }
        return vfs_proc_read(fs_nodes[node].name, buf, max_size);
    }

    if (fs_nodes[node].type == FS_DEV) {
        if (strcmp(fs_nodes[node].name, "zero") == 0) {
            memset(buf, 0, max_size);
            return max_size;
        } else if (strcmp(fs_nodes[node].name, "null") == 0) {
            return 0; // EOF immediately
        } else if (strcmp(fs_nodes[node].name, "random") == 0) {
            // Kernel CSPRNG (v38.52): ChaCha8 DRBG fed from timer/kbd/mouse
            // jitter, seeded at boot. Cannot fail by the time user apps read.
            if (get_random_bytes(buf, (uint32_t)max_size) == 0) return max_size;
            return 0;   // unseeded (should not happen post-boot)
        }
        return -2; // Unknown device
    }

    // v38.96: tmpfs — RAM-backed content, no disk, no pcache involved.
    if (fs_nodes[node].type == FS_RAM_FILE) {
        return tmpfs_read_whole(node, buf, max_size);
    }

    if (fs_nodes[node].type == FS_EXT2_FILE) {
        extern int ext2_read_file_data(uint32_t inode_num, char* buf, int max_size);
        if (mount_select_for_node(node) != 0) return -1;
        int bytes = ext2_read_file_data(fs_nodes[node].ext2_inode, buf, max_size);
        if (bytes >= 0 && bytes < max_size) buf[bytes] = '\0';
        return bytes;
    }
    
    if (fs_nodes[node].type == FS_FAT32_FILE) {
        extern int fat32_read_file(uint32_t first_cluster, char* buf, int max_size);
        if (mount_select_for_node(node) != 0) return -1;
        int sz = fs_nodes[node].size;
        if (sz > max_size) sz = max_size;
        int bytes = fat32_read_file((uint32_t)fs_nodes[node].data_sector, buf, sz);
        if (bytes >= 0 && bytes < max_size) buf[bytes] = '\0';
        return bytes;
    }
    
    if (fs_nodes[node].type != FS_FILE) return -2;
    
    int size = fs_nodes[node].size;
    if (size > max_size) size = max_size;
    if (size <= 0) { buf[0] = '\0'; return 0; }
    
    // Page-cache fast path: the first read of a file primes the whole-file
    // cache (pcache_insert below); every later read of the same file is then
    // served from RAM instead of one PIO transfer per sector.
    int cached = pcache_read(node, fs_nodes[node].size, buf, 0, size);
    if (cached >= 0) {
        if (cached < max_size) buf[cached] = '\0';
        return cached;
    }
    
    int sector = fs_nodes[node].data_sector;
    if (sector <= 0 || sector >= VFS_DISK_SECTORS) { buf[0] = '\0'; return 0; }
    
    // A corrupt node can claim sectors past the end of the disk;
    // clamp so ata_read_sector never walks off the image.
    int max_readable = (VFS_DISK_SECTORS - sector) * 512;
    if (size > max_readable) size = max_readable;
    if (size <= 0) { buf[0] = '\0'; return 0; }
    
    // Read sectors in multi-sector PIO batches (v38.25): one ATA command per
    // up-to-16-sector run instead of one per sector. Only WHOLE sectors are
    // batched straight into the caller's buffer — the partial tail sector is
    // read into a temp and copied, so a small caller buffer (e.g. the 4-byte
    // magic check) can never be overrun by a full 512-byte sector.
    int secs_full = size / 512;
    int s = 0;
    while (s < secs_full) {
        int batch = block_batch_limit((unsigned int)(sector + s), secs_full - s);
        block_read(0, (unsigned int)(sector + s), batch,
                               (unsigned char*)buf + s * 512);
        s += batch;
    }
    int tail = size - secs_full * 512;
    if (tail > 0) {
        unsigned char tmp[512];
        block_read(0, (unsigned int)(sector + secs_full), 1, tmp);
        memcpy(buf + secs_full * 512, tmp, tail);
    }
    
    // Prime the cache with the bytes just read — a second read of this file
    // (cat, app relaunch, mmap fault) never touches the disk again.
    // pcache_insert copies into its own buffer and skips files bigger than
    // PCACHE_MAX_FILE.
    pcache_insert(node, buf, size);
    
    // Only terminate if the data left room — size == max_size means the file
    // exactly filled the caller's buffer and buf[size] is one past the end.
    if (size < max_size) buf[size] = '\0';
    return size;
}
int vfs_read_file(const char* path, char* buf, int max_size) {
    vfs_lock_acquire();
    int r = vfs_read_file_unlocked(path,  buf,  max_size);
    vfs_lock_release();
    return r;
}

// Offset-aware read by node index WITHOUT vfs_lock. Used by the mmap
// page-fault handler: a user fault can fire while the SAME CPU is inside a
// VFS call (e.g. SYS_READ copying into an mmap'd user buffer), so taking
// vfs_lock here would self-deadlock. We take only ata_lock (innermost in the
// task > fd > vfs > ata ordering), which is never held while the holder waits
// on anything we need — bounded waits only. Plain FS_FILE nodes only.
int vfs_read_file_offset(int node, int offset, char* buf, int len) {
    if (node < 0 || node >= MAX_NODES) return -1;
    if (!fs_nodes[node].in_use) return -1;
    if (offset < 0 || len <= 0) return -1;

    int size = fs_nodes[node].size;

    // Backend files (v38.53 fd fix): ext2/FAT32 get real offset-aware reads
    // via range helpers, so descriptor offsets (lseek + sequential read)
    // work on mounted volumes exactly like on native FS_FILE nodes. Only
    // ata_lock is taken below — same leaf-lock rule as the native path.
    if (fs_nodes[node].type == FS_EXT2_FILE) {
        if (offset >= size) return 0;
        if (len > size - offset) len = size - offset;
        if (mount_select_for_node(node) != 0) return -1;
        extern int ext2_read_file_range(uint32_t inode_num, uint32_t offset,
                                        char* buf, int len);
        return ext2_read_file_range(fs_nodes[node].ext2_inode, (uint32_t)offset,
                                    buf, len);
    }
    if (fs_nodes[node].type == FS_FAT32_FILE) {
        if (offset >= size) return 0;
        if (len > size - offset) len = size - offset;
        if (mount_select_for_node(node) != 0) return -1;
        extern int fat32_read_file_range(uint32_t first_cluster, int offset,
                                         char* buf, int len);
        return fat32_read_file_range((uint32_t)fs_nodes[node].data_sector,
                                     offset, buf, len);
    }

    // v38.96: tmpfs — RAM-backed content (offset-aware; no ata_lock needed).
    if (fs_nodes[node].type == FS_RAM_FILE) {
        int avail = size - offset;
        if (avail <= 0) return 0;
        if (len > avail) len = avail;
        return tmpfs_read_range(node, offset, buf, len);
    }

    if (fs_nodes[node].type != FS_FILE) return -1;
    if (offset >= size) return 0;
    if (len > size - offset) len = size - offset;
    if (len <= 0) return 0;

    // Page-cache fast path (also serves the mmap fault path, which runs
    // without vfs_lock — pcache_lock is a leaf below vfs_lock, so this never
    // re-enters the lock the fault may have interrupted). The copy happens
    // inside pcache_read: a concurrent evict can no longer free the buffer
    // under this memcpy (Batch A UAF fix).
    int got = pcache_read(node, size, buf, offset, len);
    if (got >= 0) return got;

    // Cold miss at offset 0: read the WHOLE file into the cache once, then
    // serve the requested window from it. A subsequent read — even at a later
    // offset (sequential fd reads, later mmap pages) — is then a RAM hit.
    if (offset == 0 && size <= PCACHE_MAX_FILE) {
        char* tmp = (char*)kmalloc(size);
        if (tmp) {
            int psector = fs_nodes[node].data_sector;
            // Same clamp as the non-cached path: a corrupt node must never
            // make the prime loop walk off the end of the disk image.
            int prime_size = size;
            int max_readable = (VFS_DISK_SECTORS - psector) * 512;
            if (psector > 0 && psector < VFS_DISK_SECTORS && prime_size > max_readable)
                prime_size = max_readable;
            if (psector > 0 && psector < VFS_DISK_SECTORS && prime_size > 0) {
                // Multi-sector PIO (v38.25): batch the prime read. Whole
                // sectors go straight into tmp; the partial tail sector is
                // read alone so tmp (exactly prime_size bytes) never overflows.
                int pfull = prime_size / 512;
                int ps = 0;
                while (ps < pfull) {
                    int batch = block_batch_limit((unsigned int)psector + ps, pfull - ps);
                    block_read(0, (unsigned int)psector + ps, batch,
                                           (unsigned char*)tmp + ps * 512);
                    ps += batch;
                }
                int ptail = prime_size - pfull * 512;
                if (ptail > 0) {
                    unsigned char t2[512];
                    block_read(0, (unsigned int)psector + pfull, 1, t2);
                    memcpy(tmp + pfull * 512, t2, ptail);
                }
                pcache_insert(node, tmp, prime_size);
                got = pcache_read(node, prime_size, buf, offset, len);
                if (got >= 0) {
                    kfree(tmp);
                    return got;
                }
            }
            kfree(tmp);
        }
    }

    int sector = fs_nodes[node].data_sector + (offset / 512);
    if (sector < 0 || sector >= VFS_DISK_SECTORS) return -1;
    // Clamp so a corrupt node can never walk off the disk image.
    int max_readable = (VFS_DISK_SECTORS - sector) * 512;
    if (len > max_readable) len = max_readable;

    int in_off = offset % 512;
    int remaining = len;
    int done = 0;
    // Head: the first (possibly partial) sector is read alone; everything
    // after it is sector-aligned, so the middle can use multi-sector PIO
    // batches straight into the caller's buffer (v38.25).
    if (in_off > 0) {
        unsigned char tmp[512];
        block_read(0, (unsigned int)sector++, 1, tmp);
        int chunk = 512 - in_off;
        if (chunk > remaining) chunk = remaining;
        memcpy(buf + done, tmp + in_off, chunk);
        done += chunk;
        remaining -= chunk;
    }
    if (remaining > 0) {
        int secs = remaining / 512;
        int s = 0;
        while (s < secs) {
            int batch = block_batch_limit((unsigned int)sector + s, secs - s);
            block_read(0, (unsigned int)sector + s, batch,
                                   (unsigned char*)buf + done + s * 512);
            s += batch;
        }
        done += secs * 512;
        remaining -= secs * 512;
        sector += secs;
    }
    // Tail: the final partial sector.
    if (remaining > 0) {
        unsigned char tmp[512];
        block_read(0, (unsigned int)sector, 1, tmp);
        memcpy(buf + done, tmp, remaining);
    }
    return len;
}

static int vfs_alloc_sectors(int sectors_needed, int exclude_node) {
    // VFS_DATA_START begins at 2049 (1 magic + 2048 node sectors with the
    // 2048-node table, v5). sector_map is VFS_DISK_SECTORS bytes (4 KB of
    // stack) so marking [0, VFS_DATA_START) as metadata is in-bounds by
    // construction.
    uint8_t sector_map[VFS_DISK_SECTORS];
    memset(sector_map, 0, sizeof(sector_map));
    
    // Mark VFS metadata and node sectors (0 to VFS_DATA_START-1) as allocated.
    for (int i = 0; i < VFS_DATA_START; i++) {
        sector_map[i] = 1;
    }
    
    // Scan all active files to populate the allocation map.
    for (int i = 0; i < MAX_NODES; i++) {
        if (fs_nodes[i].in_use && fs_nodes[i].type == FS_FILE && fs_nodes[i].data_sector > 0 && i != exclude_node) {
            int node_sectors = (fs_nodes[i].size + 511) / 512;
            if (node_sectors < 1) node_sectors = 1; // min 1 sector allocated
            for (int s = 0; s < node_sectors; s++) {
                int sector = fs_nodes[i].data_sector + s;
                if (sector < VFS_DISK_SECTORS) {
                    sector_map[sector] = 1;
                }
            }
        }
    }
    
    // Find first contiguous block of free sectors
    for (int i = VFS_DATA_START; i <= VFS_DISK_SECTORS - sectors_needed; i++) {
        int found = 1;
        for (int s = 0; s < sectors_needed; s++) {
            if (sector_map[i + s]) {
                found = 0;
                break;
            }
        }
        if (found) {
            return i;
        }
    }
    
    return -1; // Disk Full / Out of contiguous space
}

static int vfs_write_file_unlocked(const char* path, const char* data, int size) {
    int node = vfs_get_node(path);
    if (node < 0) return -1;

    if (fs_nodes[node].type == FS_DEV) {
        if (strcmp(fs_nodes[node].name, "null") == 0 || strcmp(fs_nodes[node].name, "zero") == 0) {
            return size; // Discard data successfully
        } else if (strcmp(fs_nodes[node].name, "random") == 0) {
            return size; // Writes to /dev/random are ignored (or could add entropy)
        }
        return -2;
    }

    if (fs_nodes[node].type == FS_EXT2_FILE) {
        if (mount_select_for_node(node) != 0) return -1;
        int r = ext2_write_file_data(fs_nodes[node].ext2_inode, data, size);
        if (r >= 0) {
            fs_nodes[node].size = r;
            // v38.159: the file's node record is part of the write — if the
            // node table could not be saved, the write did not land.
            if (!vfs_seeding && vfs_save() != 0) return -1;
        }
        return r;
    }

    // v38.91: /proc/sys tunables — echo a value in, a kernel knob changes.
    if (fs_nodes[node].type == FS_PROC) {
        int rc = vfs_proc_sys_write(fs_nodes[node].name, data, size);
        if (rc != -100) return rc;   // -100 = not a sys node, keep falling through
    }

    if (fs_nodes[node].type == FS_FAT32_FILE) {
        extern int fat32_write_file(uint32_t first_cluster, const char* buf, int size);
        if (mount_select_for_node(node) != 0) return -1;
        extern int fat32_update_dirent(uint32_t parent_cluster, const char* name,
                                       uint32_t first_cluster, uint32_t size);
        int nc = fat32_write_file((uint32_t)fs_nodes[node].data_sector, data, size);
        if (nc >= 0) {
            int parent = fs_nodes[node].parent;
            if (parent >= 0 && fs_nodes[parent].type == FS_FAT32_DIR) {
                // v38.159: the dirent carries the size and the first cluster —
                // if it did not reach the medium, the file's contents are not
                // addressable and the write must be reported as failed.
                if (fat32_update_dirent((uint32_t)fs_nodes[parent].data_sector,
                                        fs_nodes[node].name, (uint32_t)nc,
                                        (uint32_t)size) != 0) {
                    write_serial_string("[VFS] fat32 write: dirent update refused\n");
                    return -1;
                }
            }
            fs_nodes[node].data_sector = nc;
            fs_nodes[node].size = size;
            if (!vfs_seeding && vfs_save() != 0) return -1;
        }
        return (nc >= 0) ? size : nc;
    }

    // v38.96: tmpfs — write the RAM buffer directly (whole-file semantics,
    // matching the native path; no sectors, no save, no pcache).
    if (fs_nodes[node].type == FS_RAM_FILE) {
        return tmpfs_write_whole(node, data, size);
    }

    if (fs_nodes[node].type != FS_FILE) return -2;
    
    // Remember the node's on-disk record so vfs_save() can be skipped when a
    // same-size in-place write leaves it unchanged (see below).
    int old_size = fs_nodes[node].size;
    int old_sector = fs_nodes[node].data_sector;
    
    // Calculate how many sectors needed
    int sectors_needed = (size + 511) / 512;
    if (sectors_needed < 1) sectors_needed = 1;
    
    // Reuse existing data sector if it fits, otherwise allocate new contiguous space
    int start_sector = fs_nodes[node].data_sector;
    int old_sectors = (fs_nodes[node].size + 511) / 512;
    if (old_sectors < 1) old_sectors = 1;
    
    if (start_sector > 0 && sectors_needed > old_sectors) {
        start_sector = 0; // relocation needed
    }
    
    if (start_sector == 0) {
        start_sector = vfs_alloc_sectors(sectors_needed, node);
        if (start_sector < 0) {
            write_serial_string("[VFS] write failed: Disk Full / Out of contiguous space\n");
            return -3; // Disk Full
        }
        fs_nodes[node].data_sector = start_sector;
    }
    
    // Write data sectors
    // Multi-sector PIO (v38.25): write up to BLOCK_BATCH_MAX sectors per
    // command, zero-padding the partial tail sector inside the batch buffer.
    int secs = (size + 511) / 512;
    int s = 0;
    int io_failed = 0;   // v38.159: any refused sector fails the whole write
    unsigned char* wbuf = (unsigned char*)kmalloc(BLOCK_BATCH_MAX * 512);
    if (wbuf) {
        while (s < secs) {
            int batch = block_batch_limit((unsigned int)(start_sector + s), secs - s);
            memset(wbuf, 0, batch * 512);
            int n = batch * 512;
            if (s * 512 + n > size) n = size - s * 512;
            if (n > 0) memcpy(wbuf, data + s * 512, n);
            if (block_write(0, (unsigned int)(start_sector + s),
                                        batch, wbuf) != 0) {
                io_failed = 1;
                break;
            }
            s += batch;
        }
        kfree(wbuf);
    } else {
        // Heap unavailable: fall back to per-sector writes.
        int remaining = size;
        int offset = 0;
        int sector = start_sector;
        while (remaining > 0) {
            unsigned char tmp[512];
            memset(tmp, 0, 512);
            int chunk = remaining > 512 ? 512 : remaining;
            if (chunk > 0) memcpy(tmp, data + offset, chunk);
            if (block_write(0, (unsigned int)sector++, 1, tmp) < 0) {
                io_failed = 1;
                break;
            }
            offset += 512;
            remaining -= 512;
        }
    }
    if (io_failed) {
        write_serial_string("[VFS] write failed: the drive refused the data sectors\n");
        return -1;
    }
    
    fs_nodes[node].size = size;
    // Keep the page cache coherent: the cache mirrors the disk, so a
    // successful write-through replaces the cached copy (or drops it when the
    // file is now too big / empty to cache).
    pcache_insert(node, data, size);
    // v38.86: hard-link aliases share this data span — mirror the new size
    // (and relocated data_sector) onto every alias and drop their caches, so
    // the other name never serves a stale length/content.
    vfs_sync_aliases_unlocked(node);
    // The node table's on-disk record changed only when the size or the data
    // sector moved. A same-size in-place rewrite leaves the persisted record
    // identical — the file data itself was already written above — so skip
    // the 256-sector vfs_save(), the dominant cost of small file writes.
    if (!vfs_seeding && (size != old_size || fs_nodes[node].data_sector != old_sector)) {
        // v38.159: the file data reached the medium, but if the node-table
        // record could not be persisted the write is not durable — report it.
        if (vfs_save() != 0) {
            write_serial_string("[VFS] write failed: node table save refused\n");
            return -1;
        }
    }
    return size;
}
int vfs_write_file(const char* path, const char* data, int size) {
    vfs_lock_acquire();
    int r = vfs_write_file_unlocked(path,  data,  size);
    vfs_lock_release();
    return r;
}

// --- Find path with parent resolution ---

static int vfs_find_path_unlocked(const char* path, int* parent_dir) {
    char resolved[MAX_PATH];
    vfs_resolve_path(path, resolved, MAX_PATH);
    
    if (strcmp(resolved, "/") == 0) {
        if (parent_dir) *parent_dir = -1;
        return 0;
    }
    
    // Parse into components, find parent
    char comps[MAX_PATH/2][MAX_FILENAME];
    int ncomp = split_path(resolved, comps);
    if (ncomp < 0) {
        if (parent_dir) *parent_dir = -1;
        return -1;
    }
    if (ncomp == 0) {
        if (parent_dir) *parent_dir = -1;
        return 0;
    }
    
    // Walk to parent directory (all components except last)
    int cur = 0;
    for (int i = 0; i < ncomp - 1; i++) {
        char lc_name[MAX_FILENAME];
        strtolower(lc_name, comps[i]);
        
        int found = -1;
        for (int j = 0; j < MAX_NODES; j++) {
            if (!fs_nodes[j].in_use) continue;
            if (fs_nodes[j].parent != cur) continue;
            
            char lc_node[MAX_FILENAME];
            strtolower(lc_node, fs_nodes[j].name);
            if (strcmp(lc_node, lc_name) == 0) {
                found = j;
                break;
            }
        }
        if (found < 0) return -1;
        cur = found;
    }
    
    if (parent_dir) *parent_dir = cur;
    
    // Find the last component in parent directory
    char lc_name[MAX_FILENAME];
    strtolower(lc_name, comps[ncomp - 1]);
    
    for (int j = 0; j < MAX_NODES; j++) {
        if (!fs_nodes[j].in_use) continue;
        if (fs_nodes[j].parent != cur) continue;
        
        char lc_node[MAX_FILENAME];
        strtolower(lc_node, fs_nodes[j].name);
        if (strcmp(lc_node, lc_name) == 0) {
            return j;
        }
    }
    
    return -1; // Last component not found
}
int vfs_find_path(const char* path, int* parent_dir) {
    vfs_lock_acquire();
    int r = vfs_find_path_unlocked(path,  parent_dir);
    vfs_lock_release();
    return r;
}

// Get parent path from a path string
static int vfs_get_parent_unlocked(const char* path, char* parent_path, int buf_size) {
    if (!path || path[0] == '\0') return -1;
    
    int len = strlen(path);
    int end = len - 1;
    
    // Strip trailing slashes
    while (end > 0 && path[end] == '/') end--;
    
    // Find last slash
    int last_slash = -1;
    for (int i = end - 1; i >= 0; i--) {
        if (path[i] == '/') {
            last_slash = i;
            break;
        }
    }
    
    if (last_slash < 0) {
        // Just a filename relative to current dir
        // Actually this means there's no parent in the path string
        // Return current dir path as parent
        return vfs_get_abs_path(get_current_dir(), parent_path, buf_size);
    }
    
    if (last_slash == 0) {
        strcpy(parent_path, "/");
    } else {
        int i;
        for (i = 0; i < last_slash && i < buf_size - 1; i++) {
            parent_path[i] = path[i];
        }
        parent_path[i] = '\0';
    }
    
    return strlen(parent_path);
}
int vfs_get_parent(const char* path, char* parent_path, int buf_size) {
    vfs_lock_acquire();
    int r = vfs_get_parent_unlocked(path,  parent_path,  buf_size);
    vfs_lock_release();
    return r;
}

// --- Listing ---

static void vfs_list_dir_unlocked(int dir_node, void (*print_fn)(const char*, unsigned char)) {
    int count = 0;
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use) continue;
        if (fs_nodes[i].parent != dir_node) continue;
        
        count++;
        
        // Print file/dir icon
        if (fs_nodes[i].type == FS_DIR || fs_nodes[i].type == FS_EXT2_DIR ||
            fs_nodes[i].type == FS_FAT32_DIR || fs_nodes[i].type == FS_RAM_DIR) {
            print_fn("[DIR]  ", 0x0B);
            print_fn(fs_nodes[i].name, 0x0B);
            print_fn("/\n", 0x0B);
        } else if (fs_nodes[i].type == FS_PROC) {
            // Virtual /proc file: content generated on read, no disk size.
            print_fn("[SYS]  ", 0x0D);
            print_fn(fs_nodes[i].name, 0x0D);
            print_fn("\n", 0x0D);
        } else {
            print_fn("[FILE] ", 0x0F);
            print_fn(fs_nodes[i].name, 0x0F);
            
            // Print size
            print_fn("  (", 0x07);
            char size_str[24];
            int n = fs_nodes[i].size;
            int si = 0;
            if (n == 0) { size_str[si++] = '0'; }
            while (n > 0) { size_str[si++] = '0' + (n % 10); n /= 10; }
            for (int j = 0; j < si/2; j++) { char t = size_str[j]; size_str[j] = size_str[si-1-j]; size_str[si-1-j] = t; }
            // Tail: up to 10 digits + " B)\n\0" needs ≥ 15 bytes
            size_str[si++] = ' ';
            size_str[si++] = 'B';
            size_str[si++] = ')';
            size_str[si++] = '\n';
            size_str[si] = '\0';
            print_fn(size_str, 0x07);
        }
    }
    
    if (count == 0) {
        print_fn("  (empty)\n", 0x07);
    }
}
void vfs_list_dir(int dir_node, void (*print_fn)(const char*, unsigned char)) {
    vfs_lock_acquire();
    vfs_list_dir_unlocked(dir_node, print_fn);
    vfs_lock_release();
}

// --- Ownership & permissions (v38.23) ---

// The POSIX permission model: each node stores a uid/gid and a 9-bit mode
// (owner/group/other rwx). The CURRENT task's uid selects the row; root
// (uid 0) bypasses everything, POSIX-style. FAT32 has no permission concept
// on disk, so its nodes are always accessible — a caller can't be locked out
// of a filesystem that can't store an owner. /proc and /dev are kernel
// nodes: treated as world-readable/writable, same as FAT32.
int vfs_check_perm(int node, uint16_t want) {
    if (node < 0 || node >= MAX_NODES) return 0;
    if (!fs_nodes[node].in_use) return 0;

    fs_type_t t = fs_nodes[node].type;
    if (t == FS_FAT32_FILE || t == FS_FAT32_DIR || t == FS_PROC || t == FS_DEV)
        return 1;   // no permission concept on these

    extern int get_current_task(void);
    extern int task_get_uid(int);
    int tid = get_current_task();
    int uid = (tid >= 0) ? task_get_uid(tid) : ROOT_UID;
    if (uid == ROOT_UID) return 1;   // root bypasses every check

    uint16_t bits;
    if (uid == fs_nodes[node].uid) {
        bits = (uint16_t)(fs_nodes[node].mode >> 6) & 0x7;   // owner row
    } else {
        // No real groups yet (every node is gid 0); treat group row as the
        // "everyone else" row for any uid that isn't the owner. This keeps
        // the group bits meaningful the day groups land.
        bits = (uint16_t)fs_nodes[node].mode & 0x7;          // other row
    }
    return (bits & ((want >> 6) & 0x7)) != 0;
}

// Write a node's ownership/mode back to an ext2 inode so chmod/chown survive
// the ext2 image, not just the VFS cache. Ext2 file-type bits (0x8000 regular,
// 0x4000 dir) are preserved; only the low 9 permission bits change.
static void vfs_ext2_sync_meta(int node) {
    if (node < 0 || node >= MAX_NODES || !fs_nodes[node].in_use) return;
    if (fs_nodes[node].type != FS_EXT2_FILE && fs_nodes[node].type != FS_EXT2_DIR) return;
    if (!fs_nodes[node].ext2_inode) return;
    if (mount_select_for_node(node) != 0) return;
    ext2_inode_t inode;
    if (ext2_read_inode(fs_nodes[node].ext2_inode, &inode) != 0) return;
    inode.i_mode = (inode.i_mode & 0xF000) | (fs_nodes[node].mode & 0x1FF);
    inode.i_uid = fs_nodes[node].uid;
    inode.i_gid = fs_nodes[node].gid;
    ext2_write_inode(fs_nodes[node].ext2_inode, &inode);
}

static int vfs_chmod_unlocked(int node, uint16_t mode) {
    if (node < 0 || node >= MAX_NODES || !fs_nodes[node].in_use) return -1;
    extern int get_current_task(void);
    extern int task_get_uid(int);
    int tid = get_current_task();
    int uid = (tid >= 0) ? task_get_uid(tid) : ROOT_UID;
    // Only the owner (or root) may change the mode.
    if (uid != ROOT_UID && uid != fs_nodes[node].uid) return -1;
    fs_nodes[node].mode = mode & 0x1FF;   // 9 permission bits only
    vfs_ext2_sync_meta(node);
    if (!vfs_seeding) vfs_save();
    return 0;
}

int vfs_chmod(const char* path, uint16_t mode) {
    vfs_lock_acquire();
    int node = vfs_get_node_unlocked(path);
    int r = (node >= 0) ? vfs_chmod_unlocked(node, mode) : -1;
    vfs_lock_release();
    return r;
}

static int vfs_chown_unlocked(int node, uint16_t uid, uint16_t gid) {
    if (node < 0 || node >= MAX_NODES || !fs_nodes[node].in_use) return -1;
    extern int get_current_task(void);
    extern int task_get_uid(int);
    int tid = get_current_task();
    int caller = (tid >= 0) ? task_get_uid(tid) : ROOT_UID;
    // Only root may transfer ownership (POSIX). A non-root caller cannot even
    // give away a file it owns — that would let users dodge quota/permissions.
    if (caller != ROOT_UID) return -1;
    fs_nodes[node].uid = uid;
    fs_nodes[node].gid = gid;
    vfs_ext2_sync_meta(node);
    if (!vfs_seeding) vfs_save();
    return 0;
}

int vfs_chown(const char* path, uint16_t uid, uint16_t gid) {
    vfs_lock_acquire();
    int node = vfs_get_node_unlocked(path);
    int r = (node >= 0) ? vfs_chown_unlocked(node, uid, gid) : -1;
    vfs_lock_release();
    return r;
}

// Kernel-only override: force a node's mode regardless of ownership (used at
// seeding time so /apps/* stays executable for the non-root user, and by the
// permission test to set up a root-owned read-only file).
int vfs_set_mode(const char* path, uint16_t mode) {
    vfs_lock_acquire();
    int node = vfs_get_node_unlocked(path);
    int r = -1;
    if (node >= 0) {
        fs_nodes[node].mode = mode & 0x1FF;
        if (!vfs_seeding) vfs_save();
        r = 0;
    }
    vfs_lock_release();
    return r;
}

// Mode-string helpers shared with `ls -l`.
static char vfs_mode_char(fs_type_t t) {
    if (t == FS_DIR || t == FS_EXT2_DIR || t == FS_FAT32_DIR) return 'd';
    if (t == FS_DEV) return 'c';
    if (t == FS_PROC) return 'p';
    if (t == FS_SYMLINK) return 'l';
    return '-';
}
void vfs_format_mode(uint16_t mode, char* out) {
    const char* rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) {
        out[i] = (mode & (0x100 >> i)) ? rwx[i] : '-';
    }
    out[9] = '\0';
}

static void vfs_list_dir_long_unlocked(int dir_node, void (*print_fn)(const char*, unsigned char)) {
    int count = 0;
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use) continue;
        if (fs_nodes[i].parent != dir_node) continue;
        count++;

        char line[192];
        int p = 0;
        line[p++] = vfs_mode_char(fs_nodes[i].type);
        char mstr[10];
        vfs_format_mode(fs_nodes[i].mode, mstr);
        for (int j = 0; j < 9; j++) line[p++] = mstr[j];
        line[p++] = ' ';
        // uid gid (right-aligned small ints)
        int nums[3] = { fs_nodes[i].uid, fs_nodes[i].gid, fs_nodes[i].size };
        for (int ni = 0; ni < 3; ni++) {
            char nb[10];
            int n = nums[ni];
            int k = 0;
            if (n == 0) nb[k++] = '0';
            while (n > 0 && k < 8) { nb[k++] = (char)('0' + (n % 10)); n /= 10; }
            for (int j = 0; j < k/2; j++) { char t = nb[j]; nb[j] = nb[k-1-j]; nb[k-1-j] = t; }
            for (int j = 0; j < k && p < 92; j++) line[p++] = nb[j];
            line[p++] = ' ';
            line[p++] = ' ';
        }
        // name
        for (int j = 0; fs_nodes[i].name[j] && p < 100; j++) line[p++] = fs_nodes[i].name[j];
        if (fs_nodes[i].type == FS_DIR || fs_nodes[i].type == FS_EXT2_DIR ||
            fs_nodes[i].type == FS_FAT32_DIR) line[p++] = '/';
        // v38.86: symlink arrow — show what the link points at.
        if (fs_nodes[i].type == FS_SYMLINK) {
            static const char arrow[] = " -> ";
            for (int j = 0; arrow[j] && p < 186; j++) line[p++] = arrow[j];
            for (int j = 0; fs_nodes[i].pad[j] && j < VFS_SYMLINK_MAX && p < 190; j++)
                line[p++] = fs_nodes[i].pad[j];
        }
        line[p++] = '\n';
        line[p] = '\0';
        print_fn(line, 0x0F);
    }
    if (count == 0) print_fn("  (empty)\n", 0x07);
}
void vfs_list_dir_long(int dir_node, void (*print_fn)(const char*, unsigned char)) {
    vfs_lock_acquire();
    vfs_list_dir_long_unlocked(dir_node, print_fn);
    vfs_lock_release();
}

static void vfs_tree_unlocked(int dir_node, int depth, void (*print_fn)(const char*, unsigned char)) {
    for (int i = 0; i < MAX_NODES; i++) {
        if (!fs_nodes[i].in_use) continue;
        if (fs_nodes[i].parent != dir_node) continue;
        
        // Print indent
        for (int d = 0; d < depth; d++) print_fn("  ", 0x0F);
        
        if (fs_nodes[i].type == FS_DIR || fs_nodes[i].type == FS_EXT2_DIR ||
            fs_nodes[i].type == FS_FAT32_DIR) {
            print_fn("[", 0x0B); print_fn(fs_nodes[i].name, 0x0B); print_fn("]\n", 0x0B);
            vfs_tree(i, depth + 1, print_fn);
        } else {
            print_fn(fs_nodes[i].name, 0x0F);
            print_fn("\n", 0x0F);
        }
    }
}
void vfs_tree(int dir_node, int depth, void (*print_fn)(const char*, unsigned char)) {
    vfs_lock_acquire();
    vfs_tree_unlocked(dir_node, depth, print_fn);
    vfs_lock_release();
}

// --- Helper Functions ---

static int vfs_is_dir_unlocked(int node) {
    if (node < 0 || node >= MAX_NODES) return 0;
    return fs_nodes[node].in_use && (fs_nodes[node].type == FS_DIR ||
        fs_nodes[node].type == FS_EXT2_DIR || fs_nodes[node].type == FS_FAT32_DIR);
}
int vfs_is_dir(int node) {
    vfs_lock_acquire();
    int r = vfs_is_dir_unlocked(node);
    vfs_lock_release();
    return r;
}

static int vfs_is_file_unlocked(int node) {
    if (node < 0 || node >= MAX_NODES) return 0;
    // FS_FAT32_FILE: files on a runtime-mounted FAT32 volume (v38.42)
    // populate as their own node type — file ops (cp, cat, ...) must accept
    // them exactly like ext2 files. Missed at mount time, so every file op
    // on a mounted FAT32 volume used to report "source not found".
    return fs_nodes[node].in_use && (fs_nodes[node].type == FS_FILE ||
        fs_nodes[node].type == FS_EXT2_FILE || fs_nodes[node].type == FS_FAT32_FILE);
}
int vfs_is_file(int node) {
    vfs_lock_acquire();
    int r = vfs_is_file_unlocked(node);
    vfs_lock_release();
    return r;
}

static int vfs_get_node_count_unlocked() {
    int count = 0;
    for (int i = 0; i < MAX_NODES; i++) {
        if (fs_nodes[i].in_use) count++;
    }
    return count;
}
int vfs_get_node_count() {
    vfs_lock_acquire();
    int r = vfs_get_node_count_unlocked();
    vfs_lock_release();
    return r;
}
