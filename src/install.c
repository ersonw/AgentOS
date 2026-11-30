/* install.c — 把 AgentOS 写到磁盘（"像装发行版一样安装"的落盘那一步）
 *
 * 为什么不在 guest 里跑 mkfs/grub-install：initramfs 里只有 busybox，没有 mkfs.ext4、
 * 没有 grub-install、也没有 sgdisk。所以分区镜像（FAT32，含内核/initramfs/EFI loader）
 * 与 GRUB 两段在宿主上预生成（scripts/08-install-assets.sh），
 * 这里只负责"原始块写"：
 *   LBA 0     : GRUB boot.img + 粘贴的分区表（1 个 0x0C 分区，起始 LBA 2048）
 *   LBA 1..   : GRUB core.img（内嵌 config：search /grub/grub.cfg → normal）
 *   LBA 2048  : p1.img 逐扇区铺开（FAT32：/boot/agentos/{vmlinuz,initramfs.cpio.gz}、/EFI/BOOT/BOOTX64.EFI）
 * 写完回读校验：MBR 签名、分区表项、目标分区首扇区的 FAT32 标记，缺一条就报失败。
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

int install_to_disk(const char *dev, const char *assets)
{
    char p1[512], bp[512], ci[512];
    snprintf(p1, sizeof(p1), "%s/p1.img", assets);
    snprintf(bp, sizeof(bp), "%s/boot.img", assets);
    snprintf(ci, sizeof(ci), "%s/core.img", assets);

    long long p1sz = file_size(p1), cisz = file_size(ci), bpsz = file_size(bp);
    if (p1sz <= 0 || cisz <= 0 || bpsz != (long long)SECTOR) {
        fprintf(stderr, "install: 资产不全 (%s=%lld %s=%lld %s=%lld)\n", p1, p1sz, ci, cisz, bp, bpsz);
        return -1;
    }
    unsigned p1sec = (unsigned)((p1sz + SECTOR - 1) / SECTOR);
    long long need = (long long)(PART_START + p1sec) * SECTOR;

    int fd = open(dev, O_RDWR | O_SYNC);
    if (fd < 0) { fprintf(stderr, "install: 打不开 %s: %s\n", dev, strerror(errno)); return -1; }
    unsigned long long cap = 0;
    if (ioctl(fd, BLKGETSIZE64, &cap) != 0) cap = 0;
    fprintf(stderr, "install: 目标 %s 容量 %.1f GB，需要 %.1f GB（分区 %u 扇区）\n",
            dev, (double)cap / 1e9, (double)need / 1e9, p1sec);
    if (cap && (long long)cap < need) {
        fprintf(stderr, "install: 磁盘太小\n"); close(fd); return -2;
    }

    long long t0 = now_ms();

    /* ---- 1. MBR：boot.img + 分区表 ---- */
    unsigned char mbr[SECTOR];
    int f = open(bp, O_RDONLY);
    if (f < 0 || read(f, mbr, SECTOR) != (ssize_t)SECTOR) { fprintf(stderr, "install: 读 boot.img 失败\n"); if (f>=0) close(f); close(fd); return -1; }
    close(f);
    memset(mbr + 446, 0, 66);                     /* 四个分区项 + 0x55AA 区 */
    unsigned char *e = mbr + 446;
    e[0] = 0x80;                                  /* 活动分区 */
    lba2chs(PART_START, e + 1);
    e[4] = 0x0C;                                  /* FAT32 LBA */
    lba2chs(PART_START + p1sec - 1, e + 5);
    memcpy(e + 8, &(unsigned){ PART_START }, 4);
    memcpy(e + 12, &p1sec, 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (write_full(fd, mbr, SECTOR, 0) != 0) { fprintf(stderr, "install: 写 MBR 失败: %s\n", strerror(errno)); close(fd); return -3; }

    /* ---- 2. core.img 紧接 MBR 放在 LBA 1 ---- */
    {
        void *cb = malloc(cisz);
        f = open(ci, O_RDONLY);
        if (!cb || f < 0 || read(f, cb, cisz) != cisz) { fprintf(stderr, "install: 读 core.img 失败\n"); free(cb); if (f>=0) close(f); close(fd); return -1; }
        close(f);
        int r = write_full(fd, cb, cisz, SECTOR);
        free(cb);
        if (r != 0) { fprintf(stderr, "install: 写 core.img 失败\n"); close(fd); return -3; }
    }
    fprintf(stderr, "install: MBR + core.img(%lld B) 就位\n", cisz);

    /* ---- 3. 分区镜像逐块铺开 ---- */
    f = open(p1, O_RDONLY);
    if (f < 0) { close(fd); return -1; }
    char *buf = malloc(CHUNK);
    if (!buf) { close(f); close(fd); return -1; }
    long long off = (long long)PART_START * SECTOR, done = 0, tlast = now_ms();
    while (done < p1sz) {
        size_t want = (size_t)((p1sz - done) > CHUNK ? CHUNK : (p1sz - done));
        ssize_t r = read(f, buf, want);
        if (r <= 0) { fprintf(stderr, "install: 读 p1.img 中断 (%lld/%lld)\n", done, p1sz); break; }
        if (write_full(fd, buf, (size_t)r, off + done) != 0) {
            fprintf(stderr, "install: 写数据失败 @%lld: %s\n", done, strerror(errno)); r = -1; break;
        }
        done += r;
        long long tnow = now_ms();
        if (tnow - tlast >= 2000 || done == p1sz) {
            fprintf(stderr, "install: %5.1f%%  %lld/%lld MB  %.1f MB/s\n",
                    (double)done * 100.0 / (double)p1sz, done >> 20, p1sz >> 20,
                    (double)done / 1048576.0 / ((double)(tnow - t0) / 1000.0));
            tlast = tnow;
        }
    }
    free(buf); close(f);
    if (done != p1sz) { close(fd); return -3; }

    fsync(fd);
    ioctl(fd, BLKFLSBUF, 0);
    ioctl(fd, BLKRRPART, 0);      /* 让内核重读分区表：/dev/vda1 立刻出现 */

    /* ---- 4. 回读校验 ---- */
    unsigned char chk[SECTOR];
    int bad = 0;
    if (pread(fd, chk, SECTOR, 0) != (ssize_t)SECTOR || chk[510] != 0x55 || chk[511] != 0xAA) {
        fprintf(stderr, "install: 校验失败：MBR 签名不对\n"); bad = 1;
    } else if (chk[446] != 0x80 || chk[450] != 0x0C) {
        fprintf(stderr, "install: 校验失败：分区项 = %02x/%02x\n", chk[446], chk[450]); bad = 1;
    } else {
        unsigned st = 0, sc = 0;
        memcpy(&st, chk + 454, 4); memcpy(&sc, chk + 458, 4);
        fprintf(stderr, "install: 分区表 ok  起始 LBA %u  扇区 %u\n", st, sc);
        if (st != PART_START || sc != p1sec) { fprintf(stderr, "install: 校验失败：分区几何不符\n"); bad = 1; }
    }
    if (!bad) {
        if (pread(fd, chk, SECTOR, (long long)PART_START * SECTOR) != (ssize_t)SECTOR) bad = 1;
        else {
            /* FAT32 引导扇区：偏移 82 起是 "FAT32   " */
            if (memcmp(chk + 0x52, "FAT32", 5) != 0) { fprintf(stderr, "install: 校验失败：分区首扇区没有 FAT32 标记（%02x %02x %02x）\n", chk[0x52], chk[0x53], chk[0x54]); bad = 1; }
            else fprintf(stderr, "install: 分区首扇区 FAT32 标记 ok（OEM=%.8s）\n", chk + 3);
        }
        if (pread(fd, chk, SECTOR, SECTOR) != (ssize_t)SECTOR) bad = 1;
        else fprintf(stderr, "install: core.img 首扇区回读 ok（%02x）\n", chk[0]);
    }
    close(fd);
    if (bad) return -4;
    fprintf(stderr, "install: 完成，用时 %.1f s，共写 %.0f MB\n",
            (double)(now_ms() - t0) / 1000.0, (double)((long long)PART_START * SECTOR + p1sz + cisz) / 1048576.0);
    return 0;
}
