/* datapart.c — 数据分区（p3）的建立、挂载与扩容
 *
 * 为什么要单独一个分区：squashfs 根是只读的，审计/会话/模型缓存都要一块能写、
 * 且能跟着磁盘长大的地方。p1 是 64MB 的 FAT32（放引导文件和一份兜底审计），
 * p3 则是「装完盘剩下的全部空间」，装的是 ext4 —— 只有 ext4 能在云主机热扩容后
 * 用 resize2fs 原地长大，FAT32 做不到。
 *
 * 装机时安装器会在 p3 的第一个扇区写 MAGIC；这里只在看到 MAGIC 且分区还没有
 * 文件系统时才格式化，绝不去碰别人的分区（避免把用户已有数据格式化）。
 */
#define _GNU_SOURCE
#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/sysmacros.h>
#include <sys/mount.h>
#include <linux/fs.h>

#define SECTOR        512
#define MAGIC         "AGENTOS-DATA-P3"
#define MKE2FS        "/opt/agentos/sbin/mke2fs"
#define RESIZE2FS     "/opt/agentos/sbin/resize2fs"
#define MNT           "/var/agent"

static int run(char *const argv[], const char *what)
{
    pid_t pid = fork();
    if (pid < 0) { logline("datapart: fork %s 失败 errno=%d", what, errno); return -1; }
    if (pid == 0) { execv(argv[0], argv); _exit(127); }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* /dev/sda2 -> 盘 /dev/sda、分区名 sda；返回 0 = 识别成功 */
static int split_dev(const char *rootdev, char *disk, size_t dcap, char *name, size_t ncap)
{
    snprintf(disk, dcap, "%s", rootdev);
    size_t l = strlen(disk);
    if (!l || disk[l-1] < '0' || disk[l-1] > '9') return -1;
    disk[l-1] = 0;                                    /* /dev/sda */
    const char *base = strrchr(disk, '/');
    snprintf(name, ncap, "%s", base ? base + 1 : disk);
    return 0;
}

static long long disk_sectors(const char *name)
{
    char p[128], buf[64] = {0};
    snprintf(p, sizeof(p), "/sys/block/%s/size", name);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    if (fscanf(f, "%63s", buf) != 1) { fclose(f); return -1; }
    fclose(f);
    return atoll(buf);
}

/* 读 MBR 第 idx 个分区项（0..3）：start/len（扇区） */
static int mbr_get(const char *diskdev, int idx, unsigned *start, unsigned *len)
{
    int fd = open(diskdev, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char m[SECTOR];
    int ok = (pread(fd, m, SECTOR, 0) == (ssize_t)SECTOR) && m[510] == 0x55 && m[511] == 0xAA;
    if (ok) {
        memcpy(start, m + 446 + 16 * idx + 8, 4);
        memcpy(len,   m + 446 + 16 * idx + 12, 4);
    }
    close(fd);
    return ok ? 0 : -1;
}

/* 把第 idx 项长度改成 len（只改长度，起点与类型不动） */
static int mbr_set_len(const char *diskdev, int idx, unsigned len)
{
    int fd = open(diskdev, O_RDWR);
    if (fd < 0) return -1;
    unsigned char m[SECTOR];
    int ok = (pread(fd, m, SECTOR, 0) == (ssize_t)SECTOR) && m[510] == 0x55 && m[511] == 0xAA;
    if (ok) {
        memcpy(m + 446 + 16 * idx + 12, &len, 4);
        ok = (pwrite(fd, m, SECTOR, 0) == (ssize_t)SECTOR);
        fsync(fd);
    }
    close(fd);
    return ok ? 0 : -1;
}

static int p3_has_magic(const char *p3)
{
    int fd = open(p3, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char s[SECTOR];
    int ok = pread(fd, s, SECTOR, 0) == (ssize_t)SECTOR && memcmp(s, MAGIC, strlen(MAGIC)) == 0;
    close(fd);
    return ok;
}

static int p3_has_ext(const char *p3)
{
    int fd = open(p3, O_RDONLY);
    if (fd < 0) { logline("datapart: open %s 失败 errno=%d", p3, errno); return 0; }
    unsigned char s[2048];
    ssize_t rd = pread(fd, s, sizeof(s), 0);
    int n = rd > (ssize_t)SECTOR ? 1 : 0;

    int ok = 0;
    if (n) {
        /* ext 超级块在偏移 1024，魔数 0x53EF 于 +0x38 */
        /* 小端读出来是 0xEF53（字节序 53 ef），不是 0x53EF —— 写反过一次，
         * 表现是"盘上明明是 ext4，却判定无文件系统" （本轮实测） */
        unsigned short m = *(unsigned short *)(s + 1024 + 0x38);
        ok = (m == 0xEF53);
    }
    close(fd);
    return ok;
}

/* 第一阶段（initramfs，还没挂任何分区）：如果磁盘比 MBR 里记录的 p3 大，
 * 就先改分区表项并让内核重读。放在这里的原因很实在：BLKRRPART 在分区已挂载时
 * 会失败（EBUSY），分区大小就不变，后面的 resize2fs 会"成功但什么也没做"（本轮实测）。 */
void datapart_pregrow(const char *rootdev)
{
    char disk[64], name[32], p3[64];
    if (split_dev(rootdev, disk, sizeof(disk), name, sizeof(name)) != 0) return;
    snprintf(p3, sizeof(p3), "%s3", disk);
    if (access(p3, F_OK) != 0) return;
    /* GPT 盘（LBA1 = "EFI PART"）不能走 MBR 改表：实测在 GPT 盘上 mbr_get(2) 读的是
     * 保护性 MBR 的第 3 项（全零），于是"预扩容"把 p3 当成从 0 开始、扩到盘尾，
     * 还往保护性 MBR 里写了假表项。GPT 盘的分区尺寸由内核直接给出，这里只需跳过。 */
    {
        int gfd = open(disk, O_RDONLY);
        unsigned char g[8] = {0};
        if (gfd >= 0) { pread(gfd, g, 8, 512); close(gfd); }
        if (memcmp(g, "EFI PART", 8) == 0) {
            logline("datapart: GPT 盘，跳过 MBR 预扩容（分区表不由 MBR 维护）");
            return;
        }
    }
    unsigned st = 0, len = 0;
    if (mbr_get(disk, 2, &st, &len) != 0) return;
    long long total = disk_sectors(name);
    if (total <= 0) return;
    long long want_last = total - 2048;
    long long have_last = (long long)st + (long long)len - 1;
    if (want_last - have_last < 2048) return;                 /* 没变大 */
    unsigned newlen = (unsigned)(want_last - (long long)st + 1);
    if (mbr_set_len(disk, 2, newlen) != 0) return;
    int dfd = open(disk, O_RDONLY);
    if (dfd >= 0) { ioctl(dfd, BLKRRPART, 0); close(dfd); }
    logline("datapart: 预扩容：磁盘 %lld 扇区，p3 由 %u 扩到 %u 扇区（内核已重读分区）",
            total, len, newlen);
}

void datapart_setup(const char *rootdev)
{
    char disk[64], name[32], p3[64];
    if (split_dev(rootdev, disk, sizeof(disk), name, sizeof(name)) != 0) {
        logline("datapart: 根设备名怪 %s，跳过", rootdev);
        return;
    }
    snprintf(p3, sizeof(p3), "%s3", disk);

    mkdir("/var", 0755);
    mkdir(MNT, 0755);

    /* 第六十八轮：装盘时选的键盘布局（install.c 写在 p3 首扇区偏移 32）。
     * 必须在 mke2fs 之前读走 —— 格式化会把标记扇区擦掉。 */
    char kbd_want[16] = {0};
    {
        int f = open(p3, O_RDONLY);
        if (f >= 0) {
            unsigned char b[64] = {0};
            if (pread(f, b, sizeof(b), 0) == (ssize_t)sizeof(b) && memcmp(b, "AGENTOS-DATA-P3", 15) == 0) {
                /* 第六十八轮：安装器把布局写在偏移 40（16..32 是 INSTALLED 标签，
                 * 写 32 会把标签最后一个字符盖掉，判重装就失效）。老盘落在 32，做一次兼容。 */
                /* 第七十轮实测缺陷：偏移 40 为空的老盘/默认盘，会继续退到偏移 32 ——
                 * 而偏移 32 正是 "AGENTOS-INSTALLED" 的最后一个字母 'D'，
                 * 结果装出 /var/agent/kbd-layout = "D\n"，每次开机都"不认识，退回 us"。
                 * 修法：只认偏移 40，且必须是真实存在的布局名。 */
                {   int n = 0;
                    while (n < 15 && b[40 + n] >= ' ' && b[40 + n] < 127) { kbd_want[n] = (char)b[40 + n]; n++; }
                    kbd_want[n] = 0;
                }
                if (strcmp(kbd_want, "us") && strcmp(kbd_want, "de") && strcmp(kbd_want, "fr"))
                    kbd_want[0] = 0;
            }
            close(f);
        }
        if (kbd_want[0]) logline("datapart: 标记扇区里带键盘布局 %s", kbd_want);
    }
    if (access(p3, F_OK) != 0) {
        logline("datapart: %s 不存在（单分区盘/旧盘），退回 p1 上的审计", p3);
        return;
    }

    /* p1 的 vfat 可能已经挂在 /var/agent：先卸下来，优先用 p3 */
    if (access(MNT "/audit.log", F_OK) == 0 || access(MNT, F_OK) == 0) umount(MNT);

    if (!p3_has_ext(p3)) {
        if (!p3_has_magic(p3)) {
            logline("datapart: %s 没有 AGENTOS 标记（不是我们建的分区），不格式化也不挂载", p3);
            return;
        }
        /* 第六十八轮实测：装机时 datapart 在 initramfs 里先跑，那里没有 mke2fs
         * （/opt/agentos/sbin 是运行镜像里的路径），原来会打一条 rc=127 的"失败"，
         * 看着像装坏了，其实 p3 留给首次启动格式化就对了。这里先找工具，
         * 找不到就干净地跳过；找到路径也按候选列表来，不再写死单一位置。 */
        const char *mk = getenv("AGO_MKE2FS");
        if (!mk || access(mk, X_OK) != 0) {
            static const char *cand[] = { "/opt/agentos/sbin/mke2fs", "/sbin/mke2fs",
                                          "/usr/sbin/mke2fs", "/bin/mke2fs", NULL };
            mk = NULL;
            for (int i = 0; cand[i]; i++) if (access(cand[i], X_OK) == 0) { mk = cand[i]; break; }
        }
        if (!mk) {
            logline("datapart: 本环境没有 mke2fs（安装器 initramfs），p3 留空给首次启动格式化");
            return;
        }
        logline("datapart: %s 是安装器预置的空数据分区，格式化 ext4（%s）", p3, mk);
        char *av[] = { (char *)mk, (char *)"-t", (char *)"ext4", (char *)"-q", (char *)"-F",
                       (char *)"-L", (char *)"agentdata", p3, NULL };
        int rc = run(av, "mke2fs");
        if (rc != 0) { logline("datapart: mke2fs(%s) 失败 rc=%d", mk, rc); }
    }

    {
        struct stat st;
        int sr = stat(p3, &st);
        logline("datapart: stat(%s)=%d mode=%o blk=%d rdev=%u:%u", p3, sr,
                sr == 0 ? (unsigned)(st.st_mode & 07777) : 0, sr == 0 ? S_ISBLK(st.st_mode) : -1,
                sr == 0 ? (unsigned)major(st.st_rdev) : 0, sr == 0 ? (unsigned)minor(st.st_rdev) : 0);
    }
    /* noatime 是 mount(2) 的 flag，不是 ext4 认识的 data 字符串：
     * 塞进 data 会被 ext4 判成 "Unknown parameter 'noatime'" 直接 EINVAL（本轮实测） */
    int mrc = mount(p3, MNT, "ext4", MS_NOATIME, NULL);
    if (mrc != 0) {
        int e1 = errno;
        mrc = mount(p3, MNT, "ext4", 0, "rw");            /* 再试一次不带任何 flag */
        if (mrc != 0)
        {
            logline("datapart: ext4 挂载 %s 失败 errno=%d (%s) / retry errno=%d (%s)，退回内存",
                    p3, e1, strerror(e1), errno, strerror(errno));
            system("dmesg | tail -8 > /tmp/klog 2>&1");
            FILE *kf = fopen("/tmp/klog", "r");
            char kl[256];
            if (kf) { while (fgets(kl, sizeof(kl), kf)) { kl[strcspn(kl, "\n")] = 0; logline("klog: %s", kl); } fclose(kf); }
        }
        return;
    }
    logline("datapart: 数据分区 %s 已挂到 %s（ext4 可写）", p3, MNT);

    {   /* 装机时选的布局落成持久文件；已存在就不覆盖（用户后来用 /kbd 改过的更重要） */
        char kp[128];
        snprintf(kp, sizeof(kp), "%s/kbd-layout", MNT);
        struct stat kst;
        /* 空文件也重写：断电时可能出现"inode 在、内容空"的半截文件 */
        int need = kbd_want[0] && (stat(kp, &kst) != 0 || kst.st_size == 0);
        if (need) {
            int fd = open(kp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                char line[24];
                int ln = snprintf(line, sizeof(line), "%s\n", kbd_want);
                int wr = (int)write(fd, line, (size_t)ln);
                /* 实测：只 fclose 不 fsync，装着装着断电/被 kill 时文件会留在盘上但内容为空
                 * （inode 已落盘、数据块还在页缓存里），下次开机会读成空布局。 */
                fsync(fd);
                close(fd);
                sync();
                logline("datapart: 装机选的键盘布局 %s 已落成 %s（写 %d B）", kbd_want, kp, wr);
            } else logline("datapart: %s 写不进去 errno=%d", kp, errno);
        }
    }

    /* ---- 扩容（第二阶段）：分区已经在上一步被内核重读成新大小，
     * 这里只负责让文件系统也长到分区末尾。
     * 判据用 BLKGETSIZE64 读**分区设备本身**的字节数——第四十五轮实测：原来用
     * mbr_get(disk,2,SECTOR) 读 MBR 第 3 项，在 GPT 盘（保护性 MBR 里只有 1 个 0xEE 项）
     * 上读出来的是错的（日志报"分区 0.6 GB / 文件系统 0.1 GB"，实际两边都是 64MB），
     * 于是每次开机都白跑一次 resize2fs；而 squashfs 里根本没带 resize2fs，rc=127。 */
    unsigned char sb[2048];
    int fdx = open(p3, O_RDONLY);
    if (fdx < 0) return;
    unsigned long long part_bytes = 0;
    int rd = (int)pread(fdx, sb, sizeof(sb), 0);
    ioctl(fdx, BLKGETSIZE64, &part_bytes);
    close(fdx);
    if (rd < 2048 || part_bytes == 0) return;
    unsigned long long fs_blocks = *(unsigned *)(sb + 1024 + 4);
    unsigned fs_bs = *(unsigned *)(sb + 1024 + 24);      /* s_log_block_size 实为 log2-10 */
    unsigned long long fs_bytes = fs_blocks * ((unsigned long long)1024 << fs_bs);
    if (part_bytes <= fs_bytes + 1048576ULL) {
        logline("datapart: 文件系统已占满 p3（%.1f MB / 分区 %.1f MB），无需扩容",
                (double)fs_bytes / 1e6, (double)part_bytes / 1e6);
        return;
    }
    if (access(RESIZE2FS, X_OK) != 0) {
        logline("datapart: p3 分区 %.1f MB > 文件系统 %.1f MB，但镜像里没有 %s，跳过扩容（数据仍可写）",
                (double)part_bytes / 1e6, (double)fs_bytes / 1e6, RESIZE2FS);
        return;
    }
    logline("datapart: p3 分区 %.1f MB 大于文件系统 %.1f MB，resize2fs 原地长大",
            (double)part_bytes / 1e6, (double)fs_bytes / 1e6);
    char *av[] = { (char *)RESIZE2FS, p3, NULL };
    int rc = run(av, "resize2fs");
    logline("datapart: resize2fs rc=%d（0=已扩到新分区末尾）", rc);
}
