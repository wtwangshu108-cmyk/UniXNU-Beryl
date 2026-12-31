// Freestanding static aarch64-linux helper for zero-wipe F2FS pinned-file allocation
// and strictly extent-fenced plaintext raw block I/O (matching Android libfiemap / DSU).
// Zero libc dependencies; compiles with clang --target=aarch64-unknown-linux-gnu -nostdlib -static -fuse-ld=lld.

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef long long          s64;
typedef unsigned long      usize;

// ARM64 Linux syscall numbers (asm-generic/unistd.h)
#define SYS_ioctl      29
#define SYS_unlinkat   35
#define SYS_fallocate  47
#define SYS_openat     56
#define SYS_close      57
#define SYS_read       63
#define SYS_write      64
#define SYS_pread64    67
#define SYS_pwrite64   68
#define SYS_sync       81
#define SYS_fsync      82
#define SYS_exit_group 94

#define AT_FDCWD   (-100)
#define O_RDONLY   0
#define O_RDWR     2
#define O_CREAT    0100
#define O_EXCL     0200
#define O_DIRECT   0200000  // ARM64 O_DIRECT = 0x10000

// ioctl numbers (Linux arm64)
#define F2FS_IOC_SET_PIN_FILE 0x4004f50dU
#define F2FS_IOC_GET_PIN_FILE 0x8004f50eU
#define FS_IOC_FIEMAP         0xc020660bU
#define BLKFLSBUF             0x00001261U
#define BLKGETSIZE64          0x80081272U

#define FIEMAP_FLAG_SYNC         0x00000001U
#define FIEMAP_EXTENT_LAST       0x00000001U
#define FIEMAP_EXTENT_UNKNOWN    0x00000002U
#define FIEMAP_EXTENT_DELALLOC   0x00000004U
#define FIEMAP_EXTENT_ENCODED    0x00000008U
#define FIEMAP_EXTENT_DATA_INLINE 0x00000200U
#define FIEMAP_EXTENT_UNWRITTEN  0x00000800U
#define FIEMAP_EXTENT_SHARED     0x00002000U
#define FIEMAP_BAD_FLAGS (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | \
    FIEMAP_EXTENT_ENCODED | FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_SHARED)

struct fiemap_extent {
    u64 fe_logical;
    u64 fe_physical;
    u64 fe_length;
    u64 fe_reserved64[2];
    u32 fe_flags;
    u32 fe_reserved[3];
};

struct fiemap {
    u64 fm_start;
    u64 fm_length;
    u32 fm_flags;
    u32 fm_mapped_extents;
    u32 fm_extent_count;
    u32 fm_reserved;
    struct fiemap_extent fm_extents[0];
};

static inline s64 sc6(s64 nr, s64 a0, s64 a1, s64 a2, s64 a3, s64 a4, s64 a5) {
    register s64 x8 __asm__("x8") = nr;
    register s64 x0 __asm__("x0") = a0;
    register s64 x1 __asm__("x1") = a1;
    register s64 x2 __asm__("x2") = a2;
    register s64 x3 __asm__("x3") = a3;
    register s64 x4 __asm__("x4") = a4;
    register s64 x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
        : "memory");
    return x0;
}

static s64 sys_openat(int dfd, const char *p, int fl, int mode) { return sc6(SYS_openat, dfd, (s64)p, fl, mode, 0, 0); }
static s64 sys_close(int fd) { return sc6(SYS_close, fd, 0, 0, 0, 0, 0); }
static s64 sys_read(int fd, void *b, usize n) { return sc6(SYS_read, fd, (s64)b, (s64)n, 0, 0, 0); }
static s64 sys_write(int fd, const void *b, usize n) { return sc6(SYS_write, fd, (s64)b, (s64)n, 0, 0, 0); }
static s64 sys_pread64(int fd, void *b, usize n, u64 off) { return sc6(SYS_pread64, fd, (s64)b, (s64)n, (s64)off, 0, 0); }
static s64 sys_pwrite64(int fd, const void *b, usize n, u64 off) { return sc6(SYS_pwrite64, fd, (s64)b, (s64)n, (s64)off, 0, 0); }
static s64 sys_ioctl(int fd, u64 req, void *arg) { return sc6(SYS_ioctl, fd, (s64)req, (s64)arg, 0, 0, 0); }
static s64 sys_fallocate(int fd, int mode, u64 off, u64 len) { return sc6(SYS_fallocate, fd, mode, (s64)off, (s64)len, 0, 0); }
static s64 sys_fsync(int fd) { return sc6(SYS_fsync, fd, 0, 0, 0, 0, 0); }
static s64 sys_sync(void) { return sc6(SYS_sync, 0, 0, 0, 0, 0, 0); }
static s64 sys_unlinkat(int dfd, const char *p, int fl) { return sc6(SYS_unlinkat, dfd, (s64)p, fl, 0, 0, 0); }
static void __attribute__((noreturn)) sys_exit(int code) { sc6(SYS_exit_group, code, 0, 0, 0, 0, 0); for (;;) {} }

static usize slen(const char *s) { usize n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void pstr(int fd, const char *s) { (void)sys_write(fd, s, slen(s)); }
static void pu64(int fd, u64 v) {
    char buf[24]; int i = 0;
    if (v == 0) { buf[i++] = '0'; }
    else { char tmp[24]; int j = 0; while (v) { tmp[j++] = (char)('0' + (v % 10)); v /= 10; } while (j--) buf[i++] = tmp[j]; }
    (void)sys_write(fd, buf, (usize)i);
}
static void ps64(int fd, s64 v) { if (v < 0) { pstr(fd, "-"); pu64(fd, (u64)(-v)); } else pu64(fd, (u64)v); }
static void phex(int fd, u64 v) {
    static const char h[] = "0123456789abcdef";
    char buf[18]; buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 16; i++) buf[2 + i] = h[(v >> (60 - i * 4)) & 0xf];
    (void)sys_write(fd, buf, 18);
}

static int parse_u64(const char *s, u64 *out) {
    if (!s || !*s) return -1;
    u64 v = 0;
    while (*s) {
        if (*s < '0' || *s > '9') return -1;
        v = v * 10 + (u64)(*s - '0');
        s++;
    }
    *out = v;
    return 0;
}

#define MAX_EXTENTS 8192
struct ext_rec {
    u64 logical;
    u64 physical;
    u64 length;
    u32 flags;
};

static struct ext_rec g_ext[MAX_EXTENTS];
static u32 g_next = 0;

// 1 MiB 4096-aligned I/O buffer for O_DIRECT
#define IO_CHUNK (1024U * 1024U)
static u8 g_iobuf[IO_CHUNK] __attribute__((aligned(4096)));

// Static buffer for FIEMAP batch queries (64 extents per ioctl)
#define FM_BATCH 64
static union {
    struct fiemap fm;
    u8 raw[sizeof(struct fiemap) + FM_BATCH * sizeof(struct fiemap_extent)];
} g_fm;

static void zero_mem(void *p, usize n) {
    u8 *b = (u8 *)p;
    for (usize i = 0; i < n; i++) b[i] = 0;
}

static int collect_and_verify_extents(int fd, u64 expect_size) {
    u32 gc_fail = 0;
    s64 rc = sys_ioctl(fd, F2FS_IOC_GET_PIN_FILE, &gc_fail);
    if (rc < 0) { pstr(2, "ERR GET_PIN_FILE rc="); ps64(2, rc); pstr(2, "\n"); return -1; }
    // In Linux F2FS (fs/f2fs/file.c), F2FS_IOC_GET_PIN_FILE returns i_gc_failures[GC_FAILURE_PIN] (0 = healthy pinned)
    if (gc_fail != 0) { pstr(2, "ERR F2FS pin GC failure count="); pu64(2, gc_fail); pstr(2, "\n"); return -2; }

    g_next = 0;
    u64 cur_log = 0;
    int saw_last = 0;
    while (!saw_last) {
        zero_mem(&g_fm, sizeof(g_fm));
        g_fm.fm.fm_start = cur_log;
        g_fm.fm.fm_length = (~0ULL) - cur_log;
        g_fm.fm.fm_flags = FIEMAP_FLAG_SYNC;
        g_fm.fm.fm_extent_count = FM_BATCH;
        rc = sys_ioctl(fd, FS_IOC_FIEMAP, &g_fm.fm);
        if (rc < 0) { pstr(2, "ERR FS_IOC_FIEMAP rc="); ps64(2, rc); pstr(2, "\n"); return -3; }
        if (g_fm.fm.fm_mapped_extents == 0) break;
        for (u32 i = 0; i < g_fm.fm.fm_mapped_extents; i++) {
            struct fiemap_extent *e = &g_fm.fm.fm_extents[i];
            if (e->fe_flags & FIEMAP_BAD_FLAGS) {
                pstr(2, "ERR bad extent flags="); phex(2, e->fe_flags); pstr(2, " at log="); pu64(2, e->fe_logical); pstr(2, "\n");
                return -4;
            }
            if (e->fe_physical == 0 || (e->fe_physical & 4095ULL) || (e->fe_length & 4095ULL) || e->fe_length == 0) {
                pstr(2, "ERR unaligned/zero extent phys="); pu64(2, e->fe_physical); pstr(2, " len="); pu64(2, e->fe_length); pstr(2, "\n");
                return -5;
            }
            if (e->fe_logical != cur_log) {
                pstr(2, "ERR non-contiguous logical extent got="); pu64(2, e->fe_logical); pstr(2, " expect="); pu64(2, cur_log); pstr(2, "\n");
                return -6;
            }
            // Coalesce adjacent physical extents cleanly
            if (g_next > 0 &&
                g_ext[g_next - 1].physical + g_ext[g_next - 1].length == e->fe_physical &&
                g_ext[g_next - 1].logical + g_ext[g_next - 1].length == e->fe_logical) {
                g_ext[g_next - 1].length += e->fe_length;
            } else {
                if (g_next >= MAX_EXTENTS) {
                    pstr(2, "ERR too many extents > "); pu64(2, MAX_EXTENTS); pstr(2, "\n");
                    return -7;
                }
                g_ext[g_next].logical = e->fe_logical;
                g_ext[g_next].physical = e->fe_physical;
                g_ext[g_next].length = e->fe_length;
                g_ext[g_next].flags = e->fe_flags;
                g_next++;
            }
            cur_log = e->fe_logical + e->fe_length;
            if (e->fe_flags & FIEMAP_EXTENT_LAST) saw_last = 1;
        }
    }
    if (expect_size != 0 && cur_log < expect_size) {
        pstr(2, "ERR total mapped="); pu64(2, cur_log); pstr(2, " < expect="); pu64(2, expect_size); pstr(2, "\n");
        return -8;
    }
    // O(N^2) physical overlap check (N <= 8192 is instant)
    for (u32 i = 0; i < g_next; i++) {
        u64 a0 = g_ext[i].physical, a1 = a0 + g_ext[i].length;
        for (u32 j = i + 1; j < g_next; j++) {
            u64 b0 = g_ext[j].physical, b1 = b0 + g_ext[j].length;
            if (a0 < b1 && b0 < a1) {
                pstr(2, "ERR overlapping physical extents\n");
                return -9;
            }
        }
    }
    return 0;
}

static void print_extents(void) {
    u64 total_blocks = 0;
    for (u32 i = 0; i < g_next; i++) {
        pu64(1, g_ext[i].logical / 4096ULL); pstr(1, " ");
        pu64(1, g_ext[i].physical / 4096ULL); pstr(1, " ");
        pu64(1, g_ext[i].length / 4096ULL); pstr(1, "\n");
        total_blocks += g_ext[i].length / 4096ULL;
    }
    pstr(1, "OK extents="); pu64(1, g_next);
    pstr(1, " total_blocks="); pu64(1, total_blocks);
    pstr(1, " pinned=1\n");
}

static int verify_blkdev_bounds(int blkfd, u64 *out_dev_size) {
    u64 dev_sz = 0;
    s64 rc = sys_ioctl(blkfd, BLKGETSIZE64, &dev_sz);
    if (rc < 0 || dev_sz == 0) { pstr(2, "ERR BLKGETSIZE64 rc="); ps64(2, rc); pstr(2, "\n"); return -1; }
    for (u32 i = 0; i < g_next; i++) {
        if (g_ext[i].physical >= dev_sz || g_ext[i].length > dev_sz - g_ext[i].physical) {
            pstr(2, "ERR extent out of blkdev bounds\n");
            return -2;
        }
    }
    *out_dev_size = dev_sz;
    return 0;
}

static int read_exact_stdin(u8 *buf, usize len) {
    usize got = 0;
    while (got < len) {
        s64 n = sys_read(0, buf + got, len - got);
        if (n <= 0) return -1;
        got += (usize)n;
    }
    return 0;
}

static int write_exact_stdout(const u8 *buf, usize len) {
    usize sent = 0;
    while (sent < len) {
        s64 n = sys_write(1, buf + sent, len - sent);
        if (n <= 0) return -1;
        sent += (usize)n;
    }
    return 0;
}

int c_main(int argc, char **argv) {
    if (argc < 3) {
        pstr(2, "Usage: hakios_f2fs_pin <alloc path size | fiemap path | write-raw path blkdev size | read-raw path blkdev size>\n");
        return 1;
    }
    const char *cmd = argv[1];

    if (streq(cmd, "alloc")) {
        if (argc != 4) return 1;
        u64 size = 0;
        if (parse_u64(argv[3], &size) != 0 || size == 0 || (size & 4095ULL)) {
            pstr(2, "ERR invalid 4K-aligned size\n"); return 2;
        }
        s64 fd = sys_openat(AT_FDCWD, argv[2], O_CREAT | O_RDWR | O_EXCL, 0600);
        if (fd < 0) { pstr(2, "ERR openat rc="); ps64(2, fd); pstr(2, "\n"); return 3; }
        u32 pin = 1;
        s64 rc = sys_ioctl((int)fd, F2FS_IOC_SET_PIN_FILE, &pin);
        if (rc < 0) {
            pstr(2, "ERR SET_PIN_FILE rc="); ps64(2, rc); pstr(2, "\n");
            sys_close((int)fd); sys_unlinkat(AT_FDCWD, argv[2], 0); return 4;
        }
        rc = sys_fallocate((int)fd, 0, 0, size);
        if (rc < 0) {
            pstr(2, "ERR fallocate rc="); ps64(2, rc); pstr(2, "\n");
            sys_close((int)fd); sys_unlinkat(AT_FDCWD, argv[2], 0); return 5;
        }
        (void)sys_fsync((int)fd);
        (void)sys_sync();
        if (collect_and_verify_extents((int)fd, size) != 0) {
            sys_close((int)fd); sys_unlinkat(AT_FDCWD, argv[2], 0); return 6;
        }
        sys_close((int)fd);
        print_extents();
        return 0;
    }

    if (streq(cmd, "fiemap")) {
        s64 fd = sys_openat(AT_FDCWD, argv[2], O_RDONLY, 0);
        if (fd < 0) { pstr(2, "ERR openat rc="); ps64(2, fd); pstr(2, "\n"); return 3; }
        if (collect_and_verify_extents((int)fd, 0) != 0) { sys_close((int)fd); return 4; }
        sys_close((int)fd);
        print_extents();
        return 0;
    }

    if (streq(cmd, "write-raw") || streq(cmd, "read-raw")) {
        if (argc != 5) return 1;
        int is_write = streq(cmd, "write-raw");
        u64 size = 0;
        if (parse_u64(argv[4], &size) != 0 || size == 0 || (size & 4095ULL)) {
            pstr(2, "ERR invalid size\n"); return 2;
        }
        s64 fd = sys_openat(AT_FDCWD, argv[2], O_RDONLY, 0);
        if (fd < 0) { pstr(2, "ERR openat file rc="); ps64(2, fd); pstr(2, "\n"); return 3; }
        if (collect_and_verify_extents((int)fd, size) != 0) { sys_close((int)fd); return 4; }
        sys_close((int)fd);

        s64 bfd = sys_openat(AT_FDCWD, argv[3], (is_write ? O_RDWR : O_RDONLY) | O_DIRECT, 0);
        if (bfd < 0) { pstr(2, "ERR openat blkdev (O_DIRECT) rc="); ps64(2, bfd); pstr(2, "\n"); return 5; }
        u64 dev_sz = 0;
        if (verify_blkdev_bounds((int)bfd, &dev_sz) != 0) { sys_close((int)bfd); return 6; }

        u64 done = 0;
        for (u32 i = 0; i < g_next && done < size; i++) {
            u64 off = g_ext[i].physical;
            u64 rem = g_ext[i].length;
            if (rem > size - done) rem = size - done;
            while (rem > 0) {
                usize chunk = rem > IO_CHUNK ? IO_CHUNK : (usize)rem;
                if (is_write) {
                    if (read_exact_stdin(g_iobuf, chunk) != 0) {
                        pstr(2, "ERR short stdin at byte "); pu64(2, done); pstr(2, "\n");
                        sys_close((int)bfd); return 7;
                    }
                    s64 w = sys_pwrite64((int)bfd, g_iobuf, chunk, off);
                    if (w != (s64)chunk) {
                        pstr(2, "ERR pwrite64 rc="); ps64(2, w); pstr(2, " off="); pu64(2, off); pstr(2, "\n");
                        sys_close((int)bfd); return 8;
                    }
                } else {
                    s64 r = sys_pread64((int)bfd, g_iobuf, chunk, off);
                    if (r != (s64)chunk) {
                        pstr(2, "ERR pread64 rc="); ps64(2, r); pstr(2, " off="); pu64(2, off); pstr(2, "\n");
                        sys_close((int)bfd); return 8;
                    }
                    if (write_exact_stdout(g_iobuf, chunk) != 0) {
                        pstr(2, "ERR stdout write failed\n");
                        sys_close((int)bfd); return 9;
                    }
                }
                off += chunk;
                rem -= chunk;
                done += chunk;
            }
        }
        if (is_write) {
            (void)sys_fsync((int)bfd);
            (void)sys_ioctl((int)bfd, BLKFLSBUF, (void *)0);
            pstr(2, "WRITE_OK bytes="); pu64(2, done); pstr(2, " extents="); pu64(2, g_next); pstr(2, "\n");
        }
        sys_close((int)bfd);
        return 0;
    }

    pstr(2, "ERR unknown cmd\n");
    return 1;
}

__attribute__((naked)) void _start(void) {
    __asm__ volatile(
        "ldr x0, [sp]\n"        // argc
        "add x1, sp, #8\n"      // argv
        "mov x29, #0\n"
        "bl c_main\n"
        "mov x8, #94\n"         // SYS_exit_group
        "svc #0\n"
    );
}
