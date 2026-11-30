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

int install_to_disk(const char *dev, const char *assets)
{
    char p1[512], p2[512], bp[512], ci[512];
    snprintf(p1, sizeof(p1), "%s/p1.img", assets);
    snprintf(p2, sizeof(p2), "%s/p2.img", assets);
    snprintf(bp, sizeof(bp), "%s/boot.img", assets);
    snprintf(ci, sizeof(ci), "%s/core.img", assets);

    long long p1sz = file_size(p1), p2sz = file_size(p2);
    long long cisz = file_size(ci), bpsz = file_size(bp);
    if (p1sz <= 0 || p2sz <= 0 || cisz <= 0 || bpsz != (long long)SECTOR) {
        fprintf(stderr, "install: 资产不全 (p1=%lld p2=%lld core=%lld boot=%lld)\n", p1sz, p2sz, cisz, bpsz);
        return -1;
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
            } else fprintf(stderr, "install: p3 标记扇区回读 ok（%u 扇区）\n", p3sec);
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
