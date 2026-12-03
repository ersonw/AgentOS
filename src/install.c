/* install.c — 把 AgentOS 写到磁盘（"像装发行版一样安装"的落盘那一步）
 *
 * guest 里没有 mkfs/grub-install/sgdisk（initramfs 只有 busybox），所以分区镜像在宿主上预生成
 * （scripts/08-install-assets.sh 造 FAT32 启动分区，scripts/09-rootfs-squashfs.sh 造 squashfs 根），
 * 这里只做"原始块写"：
 *   LBA 0          : GRUB boot.img + 分区表（p1 = 0x0C FAT32 启动分区，p2 = 0x83 Linux/squashfs 根）
 *   LBA 1..        : GRUB core.img（内嵌 config：search /grub/grub.cfg → normal）
 *   LBA p1start    : p1.img（/boot/agentos/{vmlinuz,initramfs.cpio.gz} + /EFI/BOOT/BOOTX64.EFI + /grub）
 *   LBA p2start    : p2.img（squashfs 根：/opt/agentos + /models + /init + busybox）
 * 写完回读校验：MBR 签名、两条分区项几何、p1 首扇区 FAT32 标记、p2 首扇区 squashfs 魔数 "hsqs"。
 */
/* _GNU_SOURCE 由 Makefile 注入 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <linux/fs.h>

#include "install.h"

#define PART_START 2048u          /* 与 scripts/08-install-assets.sh 的约定一致 */
#define ALIGN_SECT 2048u          /* 分区按 1MB 对齐：nvme/SSD 上避免跨 erase block */
#define SECTOR     512u
#define CHUNK      (4u << 20)

static long long now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void lba2chs(unsigned lba, unsigned char *chs)
{
    unsigned c = lba / (255u * 63u), h = (lba % (255u * 63u)) / 63u, s = lba % 63u + 1u;
    if (c > 1023) { c = 1023; h = 254; s = 63; }
    chs[0] = (unsigned char)h;
    chs[1] = (unsigned char)((s & 0x3f) | ((c >> 2) & 0xc0));
    chs[2] = (unsigned char)(c & 0xff);
}

static long long file_size(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (long long)st.st_size : -1;
}

static int write_full(int fd, const void *buf, size_t n, long long off)
{
    const char *p = buf;
    while (n) {
        ssize_t w = pwrite(fd, p, n, off);
        if (w <= 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w; off += w;
    }
    return 0;
}

/* 把文件按 4MB 块铺到 fd 的 off 起，返回写入字节数（<0 失败） */
static long long copy_at(int fd, const char *path, long long off, const char *what, long long t0)
{
    long long sz = file_size(path);
    int f = open(path, O_RDONLY);
    if (sz <= 0 || f < 0) { fprintf(stderr, "install: 读 %s 失败\n", path); if (f >= 0) close(f); return -1; }
    char *buf = malloc(CHUNK);
    if (!buf) { close(f); return -1; }
    long long done = 0, tlast = now_ms();
    while (done < sz) {
        size_t want = (size_t)((sz - done) > CHUNK ? CHUNK : (sz - done));
        ssize_t r = read(f, buf, want);
        if (r <= 0) { fprintf(stderr, "install: 读 %s 中断 (%lld/%lld)\n", path, done, sz); break; }
        if (write_full(fd, buf, (size_t)r, off + done) != 0) {
            fprintf(stderr, "install: 写 %s 失败 @%lld: %s\n", what, done, strerror(errno));
            done = -1; break;
        }
        done += r;
        long long tnow = now_ms();
        if (tnow - tlast >= 2000 || done == sz) {
            fprintf(stderr, "install: %s %5.1f%%  %lld/%lld MB  %.1f MB/s\n", what,
                    (double)done * 100.0 / (double)sz, done >> 20, sz >> 20,
                    (double)done / 1048576.0 / ((double)(tnow - t0) / 1000.0));
            tlast = tnow;
        }
    }
    free(buf); close(f);
    return done == sz ? done : -1;
}

/* 安装器把用户公钥落到目标盘 p1（FAT32 ESP）的 /agentos-ssh/authorized_keys。
 * 为什么放 p1 而不是 p3：p3 在安装阶段还没有 ext4（首次启动才 mke2fs），
 * 而 p1 是安装器刚写完、内核能立即挂载的 FAT32；首启再把它复制到
 * /root/.ssh/authorized_keys（/root/.ssh 已是指向 /var/agent/ssh 的符号链接）。
 * 这样预制的 raw/qcow2 里没有固定公钥，安装盘才带用户自己的那一把。 */
static void part1_path(const char *dev, char *out, size_t cap)
{
    if (strstr(dev, "nvme") || strstr(dev, "mmcblk"))
        snprintf(out, cap, "%sp1", dev);
    else
        snprintf(out, cap, "%s1", dev);
}

static int write_boot_ssh_key(const char *dev, const char *keys)
{
    if (!keys || !*keys) return 0;
    char p1[160], mnt[] = "/tmp/agentos-p1";
    part1_path(dev, p1, sizeof(p1));

    /* BLKRRPART 之后分区节点不一定立刻出现，重试 3 秒；失败就明确报出来。 */
    for (int i = 0; i < 30; i++) {
        if (access(p1, F_OK) == 0) break;
        usleep(100 * 1000);
    }
    if (access(p1, F_OK) != 0) {
        fprintf(stderr, "install: SSH key 注入失败：分区节点 %s 未出现\n", p1);
        return -1;
    }
    mkdir(mnt, 0755);
    if (mount(p1, mnt, "vfat", 0, "iocharset=utf8") != 0) {
        fprintf(stderr, "install: SSH key 注入失败：mount %s errno=%d (%s)\n", p1, errno, strerror(errno));
        return -1;
    }

    char dir[220], path[260];
    snprintf(dir, sizeof(dir), "%s/agentos-ssh", mnt);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "install: SSH key 注入失败：mkdir %s errno=%d\n", dir, errno);
        umount2(mnt, 0);
        return -1;
    }
    snprintf(path, sizeof(path), "%s/authorized_keys", dir);
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) {
        fprintf(stderr, "install: SSH key 注入失败：open %s errno=%d\n", path, errno);
        umount2(mnt, 0);
        return -1;
    }
    size_t n = strlen(keys);
    int wr = write_full(f, keys, n, 0);
    if (wr == 0 && n && keys[n-1] != '\n') wr = write_full(f, "\n", 1, (long long)n);
    if (wr != 0) {
        fprintf(stderr, "install: SSH key 注入失败：写 %s 出错\n", path);
        close(f);
        umount2(mnt, 0);
        return -1;
    }
    fsync(f);
    close(f);
    sync();
    umount2(mnt, 0);
    fprintf(stderr, "install: SSH key 注入 ok：%s（%zu B）\n", path, n);
    return 0;
}

/* 目标盘上是否已经装过 AgentOS：p2 首扇区 "hsqs" + p3 里 ext4 超级块魔数 0xEF53（偏移 0x438）。
 * 为什么需要：装机完成会自动重启，真机上"安装介质还插着/还在启动顺序第一位"就会再次进安装器，
 * 旧逻辑二话不说把整块盘再擦一遍——用户装完改动的数据全没了。这里宁可停下来让人改启动顺序。 */
static int looks_installed(int fd, unsigned p2start, unsigned p3start)
{
    unsigned char b[SECTOR];
    if (p2start == 0) return 0;
    if (pread(fd, b, SECTOR, (long long)p2start * SECTOR) != (ssize_t)SECTOR) return 0;
    if (memcmp(b, "hsqs", 4) != 0) return 0;
    if (p3start == 0) return 0;                /* 没有数据分区的盘无从判定，按"没装过"走 */
    /* ext4 超级块在分区内偏移 1024（第二个扇区），魔数在超级块内 0x38。
     * 早期版本读的是分区首扇区 + 0x438，越过 512B 缓冲区，永远读不到 —— 实测
     * "已启动过一次的盘再插介质仍被整盘重擦"就是这个越界读造成的。 */
    if (pread(fd, b, SECTOR, (long long)p3start * SECTOR + 1024) != (ssize_t)SECTOR) return 0;
    if (b[0x38] == 0x53 && b[0x39] == 0xEF) return 1;   /* 启动过一次，p3 已是 ext4 */
    /* 还没启动过的"刚装好"盘：p3 首扇区是标记扇区，第 16 字节起写 INSTALLED 标签。 */
    if (pread(fd, b, SECTOR, (long long)p3start * SECTOR) != (ssize_t)SECTOR) return 0;
    return memcmp(b + 16, "AGENTOS-INSTALLED", 17) == 0;
}

/* AGO_INSTALL_FORCE=1 才允许在已装过的盘上重装 */
static int install_is_forced(void)
{
    const char *f = getenv("AGO_INSTALL_FORCE");
    return f && *f && strcmp(f, "0") != 0;
}


/* ================= GPT / ESP 形态（aarch64） =================
 * x86 靠 BIOS 的 boot.img(MBR)+core.img 引导，arm64 没有这两段：固件只认 GPT 里
 * type=ESP 的分区里的 /EFI/BOOT/BOOTAA64.EFI。所以安装器必须自己会写 GPT ——
 * 不能在宿主上用 parted 预生成盘（那是"给一台机器造盘"，不是"装到任意盘"）。
 * 分区项：p1 ESP(FAT32)、p2 Linux filesystem(squashfs 根)、p3 剩余空间(ext4 数据)。
 */
#define GPT_NENT 128u
#define GPT_ESZ  128u
#define GPT_ARR  (GPT_NENT * GPT_ESZ)         /* 16384 B = 32 扇区 */

static unsigned crc32_ieee(const void *buf, size_t n)
{
    static unsigned tbl[256];
    static int ready;
    if (!ready) {
        for (unsigned i = 0; i < 256; i++) {
            unsigned c = i;
            for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tbl[i] = c;
        }
        ready = 1;
    }
    const unsigned char *p = buf;
    unsigned c = 0xFFFFFFFFu;
    while (n--) c = tbl[(c ^ *p++) & 0xffu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* type GUID 在 GPT 里前三个字段是小端 */
static const unsigned char G_ESP[16]   = {0x28,0x73,0x2a,0xc1, 0x1f,0xf8, 0xd2,0x11,
                                          0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
static const unsigned char G_LINUX[16] = {0xaf,0x3d,0xc6,0x0f, 0x83,0x84, 0x72,0x47,
                                          0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};

struct gpt_hdr {
    char sig[8];
    unsigned rev, hdrsz, crc, res;
    unsigned long long mylba, altlba, first, last;
    unsigned char dguid[16];
    unsigned long long entlba;
    unsigned nent, entsz, entcrc;
} __attribute__((packed));

static void gpt_uid(unsigned char *u, const char *tag)
{
    memset(u, 0, 16);
    memcpy(u, tag, strlen(tag) > 15 ? 15 : strlen(tag));
}

static void gpt_entry(unsigned char *e, const unsigned char *type, const unsigned char *uniq,
                      unsigned long long l0, unsigned long long l1, const char *name)
{
    memcpy(e, type, 16);
    memcpy(e + 16, uniq, 16);
    memcpy(e + 32, &l0, 8);
    memcpy(e + 40, &l1, 8);
    memset(e + 48, 0, 72);
    size_t nl = strlen(name);
    for (size_t i = 0; i < nl && i < 36; i++) e[56 + i * 2] = (unsigned char)name[i];
}

static int gpt_write_hdr(int fd, struct gpt_hdr *h, int primary)
{
    h->crc = 0;
    h->crc = crc32_ieee(h, sizeof(*h));
    return write_full(fd, h, SECTOR, (long long)h->mylba * SECTOR);
}

static int install_gpt(const char *dev, const char *p1, const char *p2,
                       long long p1sz, long long p2sz, const char *ssh_keys)
{
    int fd = open(dev, O_RDWR | O_SYNC);
    if (fd < 0) { fprintf(stderr, "install: 打不开 %s: %s\n", dev, strerror(errno)); return -1; }
    unsigned long long cap = 0;
    if (ioctl(fd, BLKGETSIZE64, &cap) != 0 || cap == 0) {
        fprintf(stderr, "install: 读不到 %s 容量（不是块设备？）\n", dev); close(fd); return -2;
    }
    unsigned long long csec = cap / SECTOR;

    unsigned p1sec = (unsigned)((p1sz + SECTOR - 1) / SECTOR);
    unsigned p2start = (PART_START + p1sec + ALIGN_SECT - 1) / ALIGN_SECT * ALIGN_SECT;
    unsigned p2sec = (unsigned)((p2sz + SECTOR - 1) / SECTOR);
    p2sec = (p2sec + ALIGN_SECT - 1) / ALIGN_SECT * ALIGN_SECT;
    unsigned p3start = p2start + p2sec, p3sec = 0;
    unsigned long long tail = csec - 2048;            /* 末尾留 1MB */
    if ((long long)tail - (long long)p3start >= 2048) p3sec = (unsigned)(tail - (unsigned long long)p3start + 1);
    long long need = (long long)(p3sec ? (p3start + p3sec) : (p2start + p2sec)) * SECTOR;

    fprintf(stderr, "install: [GPT] 目标 %s 容量 %.1f GB，需要 %.1f GB\n"
                    "  p1 ESP(FAT32) LBA %u 起，%u 扇区（%.0f MB）\n"
                    "  p2 squashfs   LBA %u 起，%u 扇区（%.0f MB）\n",
            dev, (double)cap / 1e9, (double)need / 1e9,
            PART_START, p1sec, (double)p1sz / 1048576.0,
            p2start, p2sec, (double)p2sz / 1048576.0);
    if (p3sec) fprintf(stderr, "  p3 data       LBA %u 起，%u 扇区（%.1f GB，ext4 首次启动格式化）\n",
                       p3start, p3sec, (double)p3sec * SECTOR / 1e9);
    if ((long long)cap < need + (long long)GPT_ARR * 2) {
        fprintf(stderr, "install: 磁盘太小（缺 %.0f MB）\n", (double)(need - (long long)cap) / 1048576.0);
        close(fd); return -2;
    }

    if (looks_installed(fd, p2start, p3sec ? p3start : 0)) {
        if (!install_is_forced()) {
            fprintf(stderr, "install: [GPT] 目标盘上已有 AgentOS（p2 squashfs + p3 数据分区），跳过写盘\n"
                            "install: [GPT] 如需重装请在内核参数加 AGO_INSTALL_FORCE=1\n");
            close(fd); return 2;
        }
        fprintf(stderr, "install: [GPT] 目标盘已装过，AGO_INSTALL_FORCE 已置位 → 强制重装\n");
    }

    long long t0 = now_ms();

    /* ---- 1. 保护性 MBR：只放一个 0xEE 项，覆盖整盘 ---- */
    unsigned char mbr[SECTOR];
    memset(mbr, 0, sizeof(mbr));
    unsigned char *pe = mbr + 446;
    pe[4] = 0xEE;
    lba2chs(1, pe + 1);
    lba2chs((unsigned)(csec > 1023 ? 1023 : csec), pe + 5);
    unsigned mstart = 1, mlen = (unsigned)(csec > 0xFFFFFFFFull ? 0xFFFFFFFFu : csec - 1);
    memcpy(pe + 8, &mstart, 4);
    memcpy(pe + 12, &mlen, 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (write_full(fd, mbr, SECTOR, 0) != 0) {
        fprintf(stderr, "install: 写保护性 MBR 失败: %s\n", strerror(errno)); close(fd); return -3;
    }

    /* ---- 2. GPT 分区项（主在 LBA2，备份在倒数第 33 扇区） ---- */
    unsigned char *arr = calloc(1, GPT_ARR);
    if (!arr) { close(fd); return -1; }
    unsigned char uid[16];
    gpt_uid(uid, "AGENTOS-ESP");  gpt_entry(arr + 0 * GPT_ESZ, G_ESP, uid, PART_START, PART_START + p1sec - 1, "AGENTOS-ESP");
    gpt_uid(uid, "AGENTOS-ROOT"); gpt_entry(arr + 1 * GPT_ESZ, G_LINUX, uid, p2start, p2start + p2sec - 1, "AGENTOS-ROOT");
    if (p3sec) {
        gpt_uid(uid, "AGENTOS-DATA");
        gpt_entry(arr + 2 * GPT_ESZ, G_LINUX, uid, p3start, p3start + p3sec - 1, "AGENTOS-DATA");
    }
    unsigned arrcrc = crc32_ieee(arr, GPT_ARR);
    if (write_full(fd, arr, GPT_ARR, 2LL * SECTOR) != 0) {
        fprintf(stderr, "install: 写 GPT 分区项失败\n"); free(arr); close(fd); return -3;
    }

    struct gpt_hdr h;
    memset(&h, 0, sizeof(h));
    memcpy(h.sig, "EFI PART", 8);
    h.rev = 0x00010000u; h.hdrsz = sizeof(h);
    h.first = 34; h.last = csec - 34;
    gpt_uid(h.dguid, "AGENTOS-DISK-001");
    h.entlba = 2; h.nent = GPT_NENT; h.entsz = GPT_ESZ; h.entcrc = arrcrc;
    h.mylba = 1; h.altlba = csec - 1;
    if (gpt_write_hdr(fd, &h, 1) != 0) {
        fprintf(stderr, "install: 写 GPT 主头失败\n"); free(arr); close(fd); return -3;
    }
    /* 备份：先写备份分区项，再写备份头（崩在中间也还能从主头恢复） */
    if (write_full(fd, arr, GPT_ARR, (long long)(csec - 1 - GPT_ARR / SECTOR) * SECTOR) != 0) {
        fprintf(stderr, "install: 写 GPT 备份分区项失败\n"); free(arr); close(fd); return -3;
    }
    h.mylba = csec - 1; h.altlba = 1;
    if (gpt_write_hdr(fd, &h, 0) != 0) {
        fprintf(stderr, "install: 写 GPT 备份头失败\n"); free(arr); close(fd); return -3;
    }
    fprintf(stderr, "install: GPT 主/备份头 + %u 项就位（磁盘 %llu 扇区）\n",
            p3sec ? 3u : 2u, csec);

    /* ---- 3. p3 标记扇区（首次启动只看这个魔数才敢 mke2fs） ---- */
    if (p3sec) {
        unsigned char mk[SECTOR];
        memset(mk, 0, sizeof(mk));
        memcpy(mk, "AGENTOS-DATA-P3", 15);
        memcpy(mk + 16, "AGENTOS-INSTALLED", 17);   /* 见 looks_installed()：装完立刻可判重装 */
        /* 第六十八轮：装机时用户选的键盘布局（AGO_KBD_LAYOUT=de/fr）写进标记扇区偏移 32，
         * 首次启动 datapart 在 mke2fs 前读它、格式化后落成 /var/agent/kbd-layout。
         * 顺序很重要：INSTALLED 标签占 16..32（含结尾 \0），先写它再写布局，
         * 否则偏移 32 那个字节会被标签的结尾 NUL 盖掉，布局就"丢了一半"（实测踩到）。 */
        {   const char *kl = getenv("AGO_KBD_LAYOUT");
            if (!kl || !*kl) kl = "us";   /* 默认也要写：否则 datapart 在偏移 32 会读到 INSTALLED 标签的末字母 'D' */
            {
                strncpy((char *)mk + 40, kl, 15);   /* 偏移 40：16..32 已被 INSTALLED 标签占满 */
                mk[40 + 15] = 0;
                fprintf(stderr, "install: [GPT] 键盘布局标记 = %s\n", kl);
            }
        }
        if (write_full(fd, mk, SECTOR, (long long)p3start * SECTOR) != 0) {
            fprintf(stderr, "install: 写 p3 标记失败\n"); close(fd); return -3;
        }
    }

    /* ---- 4. p1（ESP：BOOTAA64.EFI + 内核 + initrd）与 p2（squashfs 根） ---- */
    if (copy_at(fd, p1, (long long)PART_START * SECTOR, "p1-ESP", t0) < 0) { close(fd); return -3; }
    if (copy_at(fd, p2, (long long)p2start * SECTOR, "p2-root", t0) < 0) { close(fd); return -3; }

    fsync(fd);
    ioctl(fd, BLKFLSBUF, 0);
    ioctl(fd, BLKRRPART, 0);
    if (ssh_keys && *ssh_keys) write_boot_ssh_key(dev, ssh_keys);

    /* ---- 5. 回读校验：GPT 签名 + 头 CRC + 三项几何 + p1/p2 魔数 ---- */
    int bad = 0;
    unsigned char chk[SECTOR];
    if (pread(fd, chk, SECTOR, SECTOR) != (ssize_t)SECTOR || memcmp(chk, "EFI PART", 8) != 0) {
        fprintf(stderr, "install: 校验失败：LBA1 没有 EFI PART\n"); bad = 1;
    } else {
        struct gpt_hdr rh;
        memcpy(&rh, chk, sizeof(rh));
        unsigned want = rh.crc, got;
        rh.crc = 0;
        got = crc32_ieee(&rh, sizeof(rh));
        if (want != got) { fprintf(stderr, "install: 校验失败：GPT 头 CRC %08x != %08x\n", want, got); bad = 1; }
        else fprintf(stderr, "install: GPT 头 CRC ok（%08x，rev %04x，项数 %u）\n", got, (rh.rev >> 16), rh.nent);

        unsigned char *ra = malloc(GPT_ARR);
        if (!ra || pread(fd, ra, GPT_ARR, 2LL * SECTOR) != (ssize_t)GPT_ARR) {
            fprintf(stderr, "install: 校验失败：读不回分区项\n"); bad = 1;
        } else {
            if (crc32_ieee(ra, GPT_ARR) != rh.entcrc) {
                fprintf(stderr, "install: 校验失败：分区项 CRC 不符\n"); bad = 1;
            }
            unsigned long long l0, l1;
            memcpy(&l0, ra + 32, 8); memcpy(&l1, ra + 40, 8);
            if (memcmp(ra, G_ESP, 16) != 0 || l0 != PART_START || l1 + 1 != (unsigned long long)(PART_START + p1sec)) {
                fprintf(stderr, "install: 校验失败：p1 ESP 项不符（LBA %llu..%llu）\n", l0, l1); bad = 1;
            } else fprintf(stderr, "install: 分区项 ok  p1 ESP LBA %llu..%llu\n", l0, l1);
            memcpy(&l0, ra + GPT_ESZ + 32, 8); memcpy(&l1, ra + GPT_ESZ + 40, 8);
            if (l0 != p2start || l1 + 1 != (unsigned long long)(p2start + p2sec)) {
                fprintf(stderr, "install: 校验失败：p2 项不符（LBA %llu..%llu）\n", l0, l1); bad = 1;
            } else fprintf(stderr, "install: 分区项 ok  p2 root LBA %llu..%llu\n", l0, l1);
            if (p3sec) {
                memcpy(&l0, ra + 2 * GPT_ESZ + 32, 8); memcpy(&l1, ra + 2 * GPT_ESZ + 40, 8);
                if (l0 != p3start) { fprintf(stderr, "install: 校验失败：p3 项不符\n"); bad = 1; }
                else fprintf(stderr, "install: 分区项 ok  p3 data LBA %llu..%llu\n", l0, l1);
            }
            /* 分区名回读（固件/系统靠它认盘） */
            unsigned char nm[72]; memset(nm, 0, sizeof(nm));
            for (int i = 0; i < 36; i++) nm[i] = ra[56 + i * 2];
            fprintf(stderr, "install: p1 名字 \"%s\"\n", nm);
            free(ra);
        }
        /* 备份头也能读回来（GPT 冗余的意义就在这） */
        if (pread(fd, chk, SECTOR, (long long)(csec - 1) * SECTOR) != (ssize_t)SECTOR || memcmp(chk, "EFI PART", 8) != 0) {
            fprintf(stderr, "install: 校验失败：备份 GPT 头读不回\n"); bad = 1;
        } else fprintf(stderr, "install: 备份 GPT 头 ok（LBA %llu）\n", csec - 1);
    }
    if (!bad) {
        if (pread(fd, chk, SECTOR, (long long)PART_START * SECTOR) != (ssize_t)SECTOR) bad = 1;
        else if (memcmp(chk + 0x52, "FAT32", 5) != 0) {
            fprintf(stderr, "install: 校验失败：p1 首扇区没有 FAT32 标记\n"); bad = 1;
        } else fprintf(stderr, "install: p1 首扇区 FAT32 标记 ok（OEM=%.8s）\n", chk + 3);
        if (!bad) {
            if (pread(fd, chk, SECTOR, (long long)p2start * SECTOR) != (ssize_t)SECTOR) bad = 1;
            else if (memcmp(chk, "hsqs", 4) != 0) {
                fprintf(stderr, "install: 校验失败：p2 首扇区不是 squashfs（%02x %02x %02x %02x）\n",
                        chk[0], chk[1], chk[2], chk[3]); bad = 1;
            } else fprintf(stderr, "install: p2 首扇区 squashfs 魔数 ok\n");
        }
        if (p3sec && !bad) {
            if (pread(fd, chk, SECTOR, (long long)p3start * SECTOR) != (ssize_t)SECTOR) bad = 1;
            else if (memcmp(chk, "AGENTOS-DATA-P3", 15) != 0) {
                fprintf(stderr, "install: 校验失败：p3 标记不对\n"); bad = 1;
            } else fprintf(stderr, "install: p3 标记扇区回读 ok（%u 扇区）\n", p3sec);
        }
    }
    free(arr);
    close(fd);
    if (bad) return -4;
    fprintf(stderr, "install: [GPT] 完成，用时 %.1f s，共写 %.0f MB\n",
            (double)(now_ms() - t0) / 1000.0, (double)(need + GPT_ARR) / 1048576.0);
    return 0;
}

int install_to_disk(const char *dev, const char *assets, const char *ssh_keys)
{
    char p1[512], p2[512], bp[512], ci[512];
    snprintf(p1, sizeof(p1), "%s/p1.img", assets);
    snprintf(p2, sizeof(p2), "%s/p2.img", assets);
    snprintf(bp, sizeof(bp), "%s/boot.img", assets);
    snprintf(ci, sizeof(ci), "%s/core.img", assets);

    long long p1sz = file_size(p1), p2sz = file_size(p2);
    long long cisz = file_size(ci), bpsz = file_size(bp);
    if (p1sz <= 0 || p2sz <= 0) {
        fprintf(stderr, "install: 资产不全 (p1=%lld p2=%lld)\n", p1sz, p2sz);
        return -1;
    }
    /* 有 BIOS 两段（boot.img 512B + core.img）→ MBR/legacy 路径（x86）；
     * 没有 → GPT/ESP 路径（aarch64，固件只认 ESP 里的 BOOTAA64.EFI） */
    if (cisz <= 0 || bpsz != (long long)SECTOR) {
        fprintf(stderr, "install: 没有 boot.img/core.img，按 GPT+ESP 写入（arm64 形态）\n");
        return install_gpt(dev, p1, p2, p1sz, p2sz, ssh_keys);
    }
    unsigned p1sec = (unsigned)((p1sz + SECTOR - 1) / SECTOR);
    unsigned p2start = (PART_START + p1sec + ALIGN_SECT - 1) / ALIGN_SECT * ALIGN_SECT;
    /* p2 也要按 1MB 对齐：镜像补齐到 1MB（09 脚本），分区同样对齐，
     * 这样"镜像长度 > 分区长度"导致 squashfs mount EINVAL 的情况不会发生 */
    unsigned p2sec = (unsigned)((p2sz + SECTOR - 1) / SECTOR);
    p2sec = (p2sec + ALIGN_SECT - 1) / ALIGN_SECT * ALIGN_SECT;
    long long need = (long long)(p2start + p2sec) * SECTOR;

    int fd = open(dev, O_RDWR | O_SYNC);
    if (fd < 0) { fprintf(stderr, "install: 打不开 %s: %s\n", dev, strerror(errno)); return -1; }
    unsigned long long cap = 0;
    if (ioctl(fd, BLKGETSIZE64, &cap) != 0) cap = 0;
    fprintf(stderr, "install: 目标 %s 容量 %.1f GB，需要 %.1f GB\n"
                    "  p1 FAT   LBA %u 起，%u 扇区（%.0f MB）\n"
                    "  p2 squashfs LBA %u 起，%u 扇区（%.0f MB）\n",
            dev, (double)cap / 1e9, (double)need / 1e9,
            PART_START, p1sec, (double)p1sz / 1048576.0,
            p2start, p2sec, (double)p2sz / 1048576.0);
    if (cap && (long long)cap < need) {
        fprintf(stderr, "install: 磁盘太小（缺 %.0f MB）\n", (double)(need - (long long)cap) / 1048576.0);
        close(fd); return -2;
    }

    /* p3 = 装完 p2 之后剩下的全部空间（对齐 1MB，末尾留 1MB 给云平台）。
     * 装机时只写"空分区 + 标记扇区"，真正的 ext4 在首次启动时用 mke2fs 建，
     * 因为 500GB 的盘在安装器里造不出同尺寸镜像（也浪费时间）。 */
    unsigned p3start = 0, p3sec = 0;
    if (cap) {
        long long tail = (long long)cap / SECTOR - 2048;      /* 末尾留 1MB */
        if (tail - (long long)need / SECTOR >= 2048) {        /* 剩余 >= 1MB 才建 */
            p3start = p2start + p2sec;
            p3sec = (unsigned)(tail - (long long)p3start + 1);
        }
    }

    if (looks_installed(fd, p2start, p3start)) {
        if (!install_is_forced()) {
            fprintf(stderr, "install: 目标盘上已有 AgentOS（p2 squashfs + p3 数据分区），跳过写盘\n"
                            "install: 如需重装请在内核参数加 AGO_INSTALL_FORCE=1\n");
            close(fd); return 2;
        }
        fprintf(stderr, "install: 目标盘已装过，AGO_INSTALL_FORCE 已置位 → 强制重装\n");
    }

    long long t0 = now_ms();

    /* ---- 1. MBR：boot.img + 三条分区项 ---- */
    unsigned char mbr[SECTOR];
    int f = open(bp, O_RDONLY);
    if (f < 0 || read(f, mbr, SECTOR) != (ssize_t)SECTOR) {
        fprintf(stderr, "install: 读 boot.img 失败\n"); if (f >= 0) close(f); close(fd); return -1;
    }
    close(f);
    memset(mbr + 446, 0, 66);                     /* 四个分区项 + 0x55AA 区 */
    unsigned char *e = mbr + 446;
    e[0] = 0x80;                                  /* 启动分区 p1 活动 */
    lba2chs(PART_START, e + 1);
    e[4] = 0x0C;                                  /* FAT32 LBA */
    lba2chs(PART_START + p1sec - 1, e + 5);
    memcpy(e + 8, &(unsigned){ PART_START }, 4);
    memcpy(e + 12, &p1sec, 4);
    unsigned char *e2 = e + 16;
    e2[0] = 0x00;
    lba2chs(p2start, e2 + 1);
    e2[4] = 0x83;                                 /* Linux：squashfs 根 */
    lba2chs(p2start + p2sec - 1, e2 + 5);
    memcpy(e2 + 8, &p2start, 4);
    memcpy(e2 + 12, &p2sec, 4);
    if (p3sec) {
        unsigned char *e3 = e + 32;
        e3[0] = 0x00;
        lba2chs(p3start, e3 + 1);
        e3[4] = 0x83;                             /* Linux：ext4 数据分区 */
        lba2chs(p3start + p3sec - 1, e3 + 5);
        memcpy(e3 + 8, &p3start, 4);
        memcpy(e3 + 12, &p3sec, 4);
    }
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (write_full(fd, mbr, SECTOR, 0) != 0) {
        fprintf(stderr, "install: 写 MBR 失败: %s\n", strerror(errno)); close(fd); return -3;
    }

    /* ---- 2. core.img 紧接 MBR 放在 LBA 1 ---- */
    {
        void *cb = malloc(cisz);
        f = open(ci, O_RDONLY);
        if (!cb || f < 0 || read(f, cb, cisz) != cisz) {
            fprintf(stderr, "install: 读 core.img 失败\n"); free(cb); if (f >= 0) close(f); close(fd); return -1;
        }
        close(f);
        int r = write_full(fd, cb, cisz, SECTOR);
        free(cb);
        if (r != 0) { fprintf(stderr, "install: 写 core.img 失败\n"); close(fd); return -3; }
    }
    fprintf(stderr, "install: MBR + core.img(%lld B) 就位\n", cisz);

    /* ---- 2.5 p3 标记扇区：首次启动只看这个魔数才敢格式化 ---- */
    if (p3sec) {
        unsigned char mk[SECTOR];
        memset(mk, 0, sizeof(mk));
        memcpy(mk, "AGENTOS-DATA-P3", 15);
        /* 同一扇区第 16 字节起写"装过了"的标签：BIOS 路径也必须写。
         * 实测漏写这一行的后果：刚装好、还没启动过一次的盘（p3 还没被格式化成 ext4）
         * 再插介质时 looks_installed() 只看得到 DATA-P3 魔数，判成"没装过" → 整盘又擦一遍。 */
        memcpy(mk + 16, "AGENTOS-INSTALLED", 17);
        /* 第六十八轮：布局必须写在标签之后（标签 16..32 含结尾 NUL，先写布局会被盖掉） */
        {   const char *kl = getenv("AGO_KBD_LAYOUT");
            if (!kl || !*kl) kl = "us";
            {
                strncpy((char *)mk + 40, kl, 15);   /* 偏移 40：16..32 已被 INSTALLED 标签占满 */
                mk[40 + 15] = 0;
                fprintf(stderr, "install: [MBR] 键盘布局标记 = %s\n", kl);
            }
        }
        if (write_full(fd, mk, SECTOR, (long long)p3start * SECTOR) != 0) {
            fprintf(stderr, "install: 写 p3 标记失败\n"); close(fd); return -3;
        }
        fprintf(stderr, "install: p3 数据分区 LBA %u 起，%u 扇区（%.1f GB，ext4 首次启动格式化）\n",
                p3start, p3sec, (double)p3sec * SECTOR / 1e9);
    }

    /* ---- 3. p1（启动分区）与 p2（squashfs 根）逐块铺开 ---- */
    if (copy_at(fd, p1, (long long)PART_START * SECTOR, "p1", t0) < 0) { close(fd); return -3; }
    if (copy_at(fd, p2, (long long)p2start * SECTOR, "p2", t0) < 0) { close(fd); return -3; }

    fsync(fd);
    ioctl(fd, BLKFLSBUF, 0);
    ioctl(fd, BLKRRPART, 0);      /* 让内核重读分区表：/dev/vda1、/dev/vda2 立刻出现 */
    if (ssh_keys && *ssh_keys) write_boot_ssh_key(dev, ssh_keys);

    /* ---- 4. 回读校验 ---- */
    unsigned char chk[SECTOR];
    int bad = 0;
    if (pread(fd, chk, SECTOR, 0) != (ssize_t)SECTOR || chk[510] != 0x55 || chk[511] != 0xAA) {
        fprintf(stderr, "install: 校验失败：MBR 签名不对\n"); bad = 1;
    } else {
        unsigned st1 = 0, sc1 = 0, st2 = 0, sc2 = 0;
        memcpy(&st1, chk + 454, 4); memcpy(&sc1, chk + 458, 4);
        memcpy(&st2, chk + 470, 4); memcpy(&sc2, chk + 474, 4);
        fprintf(stderr, "install: 分区表 ok  p1 LBA %u/%u 扇区  p2 LBA %u/%u 扇区\n", st1, sc1, st2, sc2);
        if (chk[446] != 0x80 || chk[450] != 0x0C) { fprintf(stderr, "install: 校验失败：p1 分区项 %02x/%02x\n", chk[446], chk[450]); bad = 1; }
        if (chk[462] != 0x00 || chk[466] != 0x83) { fprintf(stderr, "install: 校验失败：p2 分区项 %02x/%02x\n", chk[462], chk[466]); bad = 1; }
        if (st1 != PART_START || sc1 != p1sec || st2 != p2start || sc2 != p2sec) {
            fprintf(stderr, "install: 校验失败：分区几何不符\n"); bad = 1;
        }
    }
    if (!bad) {
        if (pread(fd, chk, SECTOR, (long long)PART_START * SECTOR) != (ssize_t)SECTOR) bad = 1;
        else if (memcmp(chk + 0x52, "FAT32", 5) != 0) {
            fprintf(stderr, "install: 校验失败：p1 首扇区没有 FAT32 标记\n"); bad = 1;
        } else fprintf(stderr, "install: p1 首扇区 FAT32 标记 ok（OEM=%.8s）\n", chk + 3);

        if (!bad) {
            if (pread(fd, chk, SECTOR, (long long)p2start * SECTOR) != (ssize_t)SECTOR) bad = 1;
            else if (memcmp(chk, "hsqs", 4) != 0) {
                fprintf(stderr, "install: 校验失败：p2 首扇区不是 squashfs（%02x %02x %02x %02x）\n",
                        chk[0], chk[1], chk[2], chk[3]); bad = 1;
            } else fprintf(stderr, "install: p2 首扇区 squashfs 魔数 ok（%c%c%c%c）\n", chk[0], chk[1], chk[2], chk[3]);
        }
        if (p3sec) {
            if (pread(fd, chk, SECTOR, (long long)p3start * SECTOR) != (ssize_t)SECTOR) bad = 1;
            else if (memcmp(chk, "AGENTOS-DATA-P3", 15) != 0) {
                fprintf(stderr, "install: 校验失败：p3 标记扇区不对\n"); bad = 1;
            } else if (memcmp(chk + 16, "AGENTOS-INSTALLED", 17) != 0) {
                fprintf(stderr, "install: 校验失败：p3 已装标签没写进去\n"); bad = 1;
            } else fprintf(stderr, "install: p3 标记扇区回读 ok（DATA-P3 + INSTALLED，%u 扇区）\n", p3sec);
        }
        if (pread(fd, chk, SECTOR, SECTOR) != (ssize_t)SECTOR) bad = 1;
        else fprintf(stderr, "install: core.img 首扇区回读 ok（%02x）\n", chk[0]);
    }
    close(fd);
    if (bad) return -4;
    fprintf(stderr, "install: 完成，用时 %.1f s，共写 %.0f MB\n",
            (double)(now_ms() - t0) / 1000.0, (double)(need + cisz) / 1048576.0);
    return 0;
}
