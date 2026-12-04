/* init.c — AgentOS PID 1（agent-init）
 *
 * 职责（按顺序，之后永不返回）：
 *   1. 挂载 /var/agent、/models（失败不致命，只记日志）
 *   2. 探测 ggml 后端（调 llama-cli --list-devices）
 *   3. 打开帧缓冲（无 /dev/fb0 时降级为离屏 + 串口日志）
 *   4. 进入 agent 主循环（事件 → 决策 → 分派 → 审计）
 */
#include "agentos.h"
#include "ui.h"
#include "engine.h"
#include "tasks.h"
#include "tool.h"
#include "install.h"
#include "tui.h"
#include "mem.h"
#include <sys/reboot.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>   /* makedev：live 根要自己 mknod /dev/loop0 */
#include <sys/stat.h>
#include <sys/statvfs.h>   /* 第八十轮：/pull 下载前查剩余空间 */
#include <strings.h>       /* strncasecmp：解析 HEAD 的 Content-Length */
#include <sys/wait.h>
#include <time.h>
#include <stdarg.h>
#include <dirent.h>
#include <glob.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <linux/uinput.h>
#include <linux/input.h>
#include <sys/utsname.h>
#include <poll.h>
#include "hw.h"
#include "input.h"

#define SHARE "/opt/agentos/share"
/* 第三方模型普遍支持很长上下文；这里按字节保留完整对话（4MB 约合几十万到百万级
 * 中文 token）。本地 1.5B 引擎不使用这份缓冲，避免把 TCG 的 prompt eval 拖爆。 */
/* 第三方 provider 的完整对话上下文：8 MiB 字符量（中文约 1M+ token，
 * 英文约 0.5–1M token 量级）。现代 API 普遍支持 1M token，这里不再用
 * 几十行/几 KB 的窗口硬截断；只有真的写满 8 MiB 才按换行边界丢最早一半。 */
#define CHAT_CTX_MAX (8u * 1024u * 1024u)
static char g_chat_ctx[CHAT_CTX_MAX];
static char g_req_ctx[CHAT_CTX_MAX + 8192u];

/* 内核命令行也能带参数：AGO_FRAME=1 AGO_KEYS="nihao SP ENTER"
 * 这样服务器/虚拟机/无键盘机器都能被脚本化验证，不必依赖物理键盘。 */
/* 第六十八轮：键盘布局的来源顺序 —— 内核参数 AGO_KBD_LAYOUT= > /var/agent/kbd-layout（
 * 用 /kbd 命令写下的持久选择，DATA 分区里）> us。每一级都留日志，别让"按 y 出 z"变成谜。 */
static void kb_layout_boot(void)
{
    const char *env = getenv("AGO_KBD_LAYOUT");
    if (env && *env) {
        int ok = input_layout_set(env);
        logline("键盘布局 AGO_KBD_LAYOUT=%s -> %s", env, ok ? input_layout_get() : "不认识，退回 us");
        if (ok) return;
    }
    FILE *f = fopen("/var/agent/kbd-layout", "r");
    if (f) {
        char b[32] = {0};
        int r = fscanf(f, "%31s", b);
        fclose(f);
        if (r == 1 && b[0]) {
            int ok = input_layout_set(b);
            logline("键盘布局 /var/agent/kbd-layout=%s -> %s", b, ok ? input_layout_get() : "不认识，退回 us");
            if (ok) return;
        }
    }
    logline("键盘布局 us（默认；/kbd de|fr 切换，或启动参数 AGO_KBD_LAYOUT=de）");
}

static void env_from_cmdline(void)
{
    /* /proc 还没挂时 fopen 直接失败：早版本在 main 开头只调一次，装机模式就没被识别成
     * 装机模式，进而把已装好的盘当成本机根切进去，之后 mkdir /install 全 ENOENT。
     * 这里加重试，调用点也挪到 /proc 挂好之后（见 main）。 */
    FILE *f = NULL;
    for (int i = 0; i < 40 && !f; i++) {
        f = fopen("/proc/cmdline", "r");
        if (!f) usleep(100 * 1000);
    }
    if (!f) { logline("cmdline: /proc/cmdline 40 次仍读不到，AGO_* 参数全部失效"); return; }
    char buf[1024];
    if (!fgets(buf, sizeof(buf), f)) { fclose(f); return; }
    fclose(f);
    char *save = NULL;
    for (char *tk = strtok_r(buf, " \n", &save); tk; tk = strtok_r(NULL, " \n", &save)) {
        if (strncmp(tk, "AGO_", 4) != 0) continue;
        char *eq = strchr(tk, '=');
        if (!eq) continue;
        *eq = 0;
        if (!getenv(tk)) setenv(tk, eq + 1, 1);
    }
}


/* 循环回路上电：initramfs 里没人跑 systemd/networkd，lo 默认是 DOWN。
 * 引擎 bind 127.0.0.1 能成功（bind 不看 lo），但 PID1 用 connect() 探活会拿到
 * ENETUNREACH —— 表现就是"引擎 pid 一直存活、端口却在监听、客户端永远连不上"。
 * 不引 iproute2，直接 IOCTL 拉起 lo，真机上同样适用。 */
static int bring_up_lo(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    int r = -1;
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        r = ioctl(fd, SIOCSIFFLAGS, &ifr);
    }
    close(fd);
    return r;
}

static int try_mount(const char *src, const char *dst)
{
    if (access(dst, F_OK) != 0) mkdir(dst, 0755);
    if (mount(src, dst, NULL, MS_BIND, NULL) == 0) { logline("mount %s -> %s ok", src, dst); return 0; }
    logline("mount %s -> %s skipped", src, dst);
    return -1;
}

/* ---- switch_root：把真根（p2 squashfs）挂上并切进去 ----
 * 为什么非做不可：只要 initramfs 里有 /init，内核就只跑 /init、不调 prepare_namespace()，
 * 也就是 root=/dev/vda2 这个参数内核自己不会用。所以"装到磁盘的系统"必须由 /init
 * 自己挂 squashfs、搬 /dev /proc /sys、chroot，再 exec 磁盘上的 /init。
 * 任何一步失败都只记日志并留在 initramfs 继续跑 —— 不静默、不把机器变砖。 */
static int cmdline_word(const char *key, char *out, size_t cap)
{
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return -1;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    size_t kl = strlen(key);
    int rc = -1;
    char *save = NULL;
    for (char *tk = strtok_r(buf, " \n", &save); tk; tk = strtok_r(NULL, " \n", &save)) {
        if (strncmp(tk, key, kl) == 0 && tk[kl] == '=') {
            snprintf(out, cap, "%s", tk + kl + 1);
            rc = 0;
            break;
        }
    }
    return rc;
}

/* 找真根分区：不认设备名。磁盘在不同机器上会是 vda/sda/nvme0n1/hda，
 * 把 root=/dev/vda2 写进菜单就是"这台机器能开、换台机器不能开"。
 * 判据只看分区内容：首 4 字节是 squashfs 魔数 "hsqs"，且里面有可执行的 /init。
 * 顺序：cmdline 的 root=（若真存在且是 squashfs）→ /proc/partitions 里逐个探。 */
static int part_is_root(const char *dev, char *why, size_t whycap)
{
    int f = open(dev, O_RDONLY);
    if (f < 0) { snprintf(why, whycap, "打不开"); return 0; }
    unsigned char m[4] = { 0 };
    ssize_t r = pread(f, m, 4, 0);
    close(f);
    if (r != 4) { snprintf(why, whycap, "读不到首扇区"); return 0; }
    if (memcmp(m, "hsqs", 4) != 0) { snprintf(why, whycap, "不是 squashfs（%02x%02x%02x%02x）", m[0], m[1], m[2], m[3]); return 0; }
    snprintf(why, whycap, "squashfs 魔数 ok");
    return 1;
}

static int find_root_dev(char *out, size_t cap)
{
    /* 1) cmdline 明确给了 root= */
    char dev[128] = "", why[64] = "";
    if (cmdline_word("root", dev, sizeof(dev)) == 0 && strncmp(dev, "/dev/", 5) == 0) {
        if (part_is_root(dev, why, sizeof(why))) { snprintf(out, cap, "%s", dev); return 0; }
        logline("switch_root: cmdline root=%s 不可用（%s），改为扫描分区", dev, why);
    }
    /* 2) 扫 /sys/block：装机分支已经用它列过块设备（同一内核、同一 sysfs，已验证可用）。
     * 每个整盘既试自己（U 盘 dd 了 squashfs 镜像的情况），也试它的分区（/sys/block/<盘>/<分区>）。 */
    DIR *bd = opendir("/sys/block");
    if (!bd) { logline("switch_root: /sys/block 打不开"); return -1; }
    struct dirent *be;
    int ndisk = 0, npart = 0, hit = 0, seen = 0;
    while ((be = readdir(bd))) {
        seen++;
        if (be->d_name[0] == '.') continue;
        if (!strncmp(be->d_name, "sr", 2) || !strncmp(be->d_name, "loop", 4) ||
            !strncmp(be->d_name, "ram", 3)) continue;
        ndisk++;
        char dev[160];
        snprintf(dev, sizeof(dev), "/dev/%s", be->d_name);
        if (part_is_root(dev, why, sizeof(why))) {
            hit++;
            logline("switch_root: 根分区 = %s（整盘，%s）", dev, why);
            snprintf(out, cap, "%s", dev);
            closedir(bd);
            return 0;
        }
        char pdir[240];
        snprintf(pdir, sizeof(pdir), "/sys/block/%s", be->d_name);
        DIR *pd = opendir(pdir);
        { /* 取证：这台盘的子项到底有什么（分区项必须有 partition 文件） */
            struct dirent *pe0; DIR *pd0 = opendir(pdir); char names[200] = "";
            while (pd0 && (pe0 = readdir(pd0))) {
                if (pe0->d_name[0] == '.') continue;
                size_t cur = strlen(names);
                snprintf(names + cur, sizeof(names) - cur, "%s ", pe0->d_name);
            }
            if (pd0) closedir(pd0);
            logline("switch_root: /sys/block/%s 子项 [%s]", be->d_name, names);
        }
        struct dirent *pe;
        while (pd && (pe = readdir(pd))) {
            /* 只跳过 "."、".."；sda 的子项 sda1/sda2 名字以 sda 开头是正常的，
             * 早先这里按"前缀相同就跳过"写错过一版，表现是分区永远 0 个。 */
            if (pe->d_name[0] == '.' || !strcmp(pe->d_name, be->d_name)) continue;
            char pp[260];
            snprintf(pp, sizeof(pp), "%s/%s/partition", pdir, pe->d_name);
            if (access(pp, F_OK) != 0) continue;      /* 不是分区项 */
            npart++;
            snprintf(dev, sizeof(dev), "/dev/%s", pe->d_name);
            if (part_is_root(dev, why, sizeof(why))) {
                hit++;
                logline("switch_root: 根分区 = %s（%s）", dev, why);
                snprintf(out, cap, "%s", dev);
                if (pd) closedir(pd);
                closedir(bd);
                return 0;
            }
        }
        if (pd) closedir(pd);
    }
    closedir(bd);
    logline("switch_root: /sys/block 共 %d 条目录项，扫了 %d 个整盘 / %d 个分区，squashfs 命中 %d 个",
            seen, ndisk, npart, hit);
    return -1;
}

/* ---- live 根：不装盘，直接挂"安装介质里那份 p2"当根 ----
 * 介质里的系统本体是一个文件 /boot/install/p2.img（squashfs），内核只能挂块设备，
 * 所以要先 isofs 挂介质、再经 loop 把 p2 变成 /dev/loop0、最后挂 squashfs。
 * 缺少这一步的表现是：插着 ISO 不装机就等于只有 initramfs —— /models 是空的，
 * 模型明明躺在盘里（749 MB 的 ISO 里 501 MB 是它），UI 却只报"未找到 GGUF 模型"。 */
#define AGO_LOOP_SET_FD 0x4C00
static char g_live_src[96];                      /* 取证用：介质设备名 */
static const char *medium_mount(const char *dev); /* 定义在装机段，live 这里先用 */   /* 取证用：介质设备名 */

static int media_live_root(void)
{
    const char *forced = getenv("AGO_LIVE_SRC");   /* 可选：AGO_LIVE_SRC=/dev/sr0 */
    int mounted = 0;
    if (mkdir("/install", 0755) != 0 && errno != EEXIST) {
        logline("live: mkdir /install 失败 errno=%d", errno);
    }
    if (forced && !strncmp(forced, "/dev/", 5)) {
        if (medium_mount(forced)) { mounted = 1; snprintf(g_live_src, sizeof(g_live_src), "%s", forced); }
    }
    if (!mounted) {
        DIR *bd = opendir("/sys/block");
        struct dirent *be;
        while (bd && (be = readdir(bd)) && !mounted) {
            const char *n = be->d_name;
            if (n[0] == '.' || !strncmp(n, "lo", 2) || !strncmp(n, "ram", 3)) continue;
            char dev[96];
            for (int k = 0; k <= 4 && !mounted; k++) {
                if (k == 0) snprintf(dev, sizeof(dev), "/dev/%s", n);
                else        snprintf(dev, sizeof(dev), "/dev/%s%d", n, k);
                if (k && access(dev, F_OK) != 0) continue;
                if (medium_mount(dev)) { mounted = 1; snprintf(g_live_src, sizeof(g_live_src), "%s", dev); break; }
            }
        }
        if (bd) closedir(bd);
    }
    if (!mounted) { logline("live: 没找到带系统的安装介质（无盘可挂、也没插 ISO/U 盘）"); return -1; }
    const char *p2 = "/install/boot/install/p2.img";
    if (access(p2, R_OK) != 0) { logline("live: %s 上没有 %s", g_live_src, p2); umount("/install"); return -1; }
    int ffd = open(p2, O_RDONLY);
    if (ffd < 0) { logline("live: 打开 %s 失败 errno=%d", p2, errno); umount("/install"); return -1; }
    /* loop 节点：devtmpfs 里通常已由 loop 模块建好（装机日志里 loop0..7 都在）；
     * 万一没有就自己 mknod(7,0)，不能因为"节点缺失"把 live 判死。 */
    int lfd = open("/dev/loop0", O_RDWR);
    if (lfd < 0) {
        mknod("/dev/loop0", S_IFBLK | 0600, makedev(7, 0));
        lfd = open("/dev/loop0", O_RDWR);
    }
    if (lfd < 0) { logline("live: 打不开 /dev/loop0 errno=%d（loop 模块没加载？）", errno); close(ffd); umount("/install"); return -1; }
    if (ioctl(lfd, AGO_LOOP_SET_FD, ffd) != 0) {
        logline("live: LOOP_SET_FD 失败 errno=%d (%s)", errno, strerror(errno));
        close(lfd); close(ffd); umount("/install"); return -1;
    }
    if (mkdir("/newroot", 0755) != 0 && errno != EEXIST) {
        logline("live: mkdir /newroot 失败 errno=%d", errno);
        close(lfd); close(ffd); umount("/install"); return -1;
    }
    if (mount("/dev/loop0", "/newroot", "squashfs", MS_RDONLY, NULL) != 0) {
        logline("live: /dev/loop0 挂 squashfs 失败 errno=%d (%s)", errno, strerror(errno));
        close(lfd); close(ffd); umount("/install"); return -1;
    }
    if (access("/newroot/init", X_OK) != 0) {
        logline("live: 介质 p2 里没有可执行的 /init，放弃 live 根");
        umount("/newroot"); close(lfd); close(ffd); umount("/install"); return -1;
    }
    logline("live: 介质 %s 的 p2.img 经 loop0 挂成根成功（不装盘也能跑完整系统）", g_live_src);
    close(lfd); close(ffd);
    return 0;
}

static void switch_to_real_root(char **argv)
{
    if (getenv("AGO_SWITCHED_ROOT")) return;          /* 已经切过：别再套娃 */
    char dev[128] = "";
    int from_media = 0;
    if (find_root_dev(dev, sizeof(dev)) != 0) {
        /* 磁盘上没有系统：先试"介质自带系统"（live），再决定是否留在 initramfs */
        if (media_live_root() != 0) return;
        snprintf(dev, sizeof(dev), "/dev/loop0");
        from_media = 1;
    }
    if (!from_media && (!getenv("AGO_DATAPART_GROW") || strcmp(getenv("AGO_DATAPART_GROW"), "0")))
        datapart_pregrow(dev);                          /* 盘变大就先扩分区（此刻还没挂任何分区） */
    if (mkdir("/newroot", 0755) != 0 && errno != EEXIST) {
        logline("switch_root: mkdir /newroot 失败 errno=%d", errno);
        return;
    }
    /* live 根在 media_live_root 里已经挂好了：再挂一次必然 EBUSY（errno=16），
     * 这一版第一跑就栽在这（日志「/dev/loop0 挂 squashfs 失败 errno=16」）。 */
    if (!from_media && mount(dev, "/newroot", "squashfs", MS_RDONLY, NULL) != 0) {
        logline("switch_root: %s 挂 squashfs 失败 errno=%d (%s)，留在 initramfs",
                dev, errno, strerror(errno));
        return;
    }
    /* 先确认新根里真有可执行的 /init，再把 /dev /proc /sys 搬过去 —— 搬早了失败就难回退 */
    if (access("/newroot/init", X_OK) != 0 &&
        access("/newroot/opt/agentos/bin/agent-init", X_OK) != 0) {
        logline("switch_root: %s 里没有可执行的 /init，留在 initramfs", dev);
        umount("/newroot");
        return;
    }
    logline("switch_root: %s squashfs 已挂到 /newroot（%s）", dev, from_media ? "介质 live 根" : "磁盘根");
    static const char *moves[] = { "/dev", "/proc", "/sys", NULL };
    for (int i = 0; moves[i]; i++) {
        char dst[64];
        snprintf(dst, sizeof(dst), "/newroot%s", moves[i]);
        mkdir(dst, 0755);
        if (mount(moves[i], dst, NULL, MS_MOVE, NULL) != 0) {
            logline("switch_root: MS_MOVE %s 失败 errno=%d（继续）", moves[i], errno);
            umount("/newroot");
            return;
        }
    }
    if (chroot("/newroot") != 0) {
        logline("switch_root: chroot 失败 errno=%d，留在 initramfs", errno);
        return;
    }
    if (chdir("/") != 0) logline("switch_root: chdir / 失败 errno=%d", errno);
    /* squashfs 是只读的，运行期要写的地方（引擎临时文件、审计落盘）用 tmpfs 顶上 */
    mount("tmpfs", "/tmp", "tmpfs", 0, "size=256M");
    mkdir("/dev/shm", 0755);
    mount("tmpfs", "/dev/shm", "tmpfs", 0, "size=64M");
    /* 数据分区必须是 p3（安装器预留的 ext4），不是 p1 —— p1 是 FAT32 引导分区，
     * 把它当 /var/agent 会让审计链写进启动盘里（本轮实测：装机盘的 p1 就被挂成了
     * 数据分区，随后磁盘侧 datapart 再把 vda3 覆盖挂上去，vfat 一直叠在下面）。
     * 顺序：先试 p3 ext4；没格式化成功（首次装机是空的）就只是建目录，交给磁盘侧
     * 的 datapart 格式化后再挂；容器/老盘没有 p3 时才退回 p1 的 FAT32。 */
    {
        char d3[128], d1[128];
        snprintf(d3, sizeof(d3), "%s", dev);
        size_t dl = strlen(d3);
        /* dev 此时可能是 /dev/loop0（live 根）：改末位数字会指向 loop3，绝不能这么推 p3 */
        if (dl && d3[dl-1] >= '0' && d3[dl-1] <= '9') d3[dl-1] = '3';
        snprintf(d1, sizeof(d1), "%s", dev);
        if (dl && d1[dl-1] >= '0' && d1[dl-1] <= '9') d1[dl-1] = '1';
        mkdir("/var", 0755); mkdir("/var/agent", 0755);
        int mrc = -1;
        if (from_media) {
            /* live 根是只读 squashfs、没有数据分区：/var/agent 用 tmpfs 顶上，
             * 否则审计日志与任务注册表都写不进去（表现是"审计: 仅内存"）。 */
            mrc = mount("tmpfs", "/var/agent", "tmpfs", 0, "size=128M");
            logline("switch_root: live 根，/var/agent 用 tmpfs %s", mrc == 0 ? "ok" : "失败（重启丢审计）");
        }
        /* mount(2) 的 data 串不接受 "rw"/"noatime" 这类挂载选项名（那是 mount(8) 的语法），
         * ext4 会把它们当未知参数直接 EINVAL —— 本轮实测 p3 已格式化也一直 errno=22。
         * 正确做法：标志位走 flags（MS_NOATIME），data 传 NULL（与 datapart.c 一致）。 */
        if (!from_media && access(d3, F_OK) == 0) mrc = mount(d3, "/var/agent", "ext4", MS_NOATIME, NULL);
        if (mrc == 0) {
            if (!from_media) logline("switch_root: 数据分区 %s 已挂到 /var/agent（ext4 可写）", d3);
        } else {
            if (!from_media) logline("switch_root: p3 %s 暂不可挂 errno=%d（首次装机未格式化，交给 datapart）", d3, errno);
            /* 有 p3 就不再退到 p1：p1 是引导分区，往里写会污染启动盘。
             * 只有整盘没有 p3（容器/老镜像）才把 p1 的 FAT32 当数据落点。 */
            if (!from_media && access(d3, F_OK) != 0 && access(d1, F_OK) == 0 && mrc != 0) {
                mrc = mount(d1, "/var/agent", "vfat", 0, "iocharset=utf8");
                if (mrc != 0) { mrc = mount(d1, "/var/agent", "vfat", 0, NULL); }
                if (mrc == 0) logline("switch_root: 退回 %s(FAT32) 当 /var/agent（审计非持久警告）", d1);
                else logline("switch_root: %s 也挂不上 errno=%d，审计退回内存", d1, errno);
            }
        }
    }
    setenv("AGO_SWITCHED_ROOT", "1", 1);
    logline("switch_root: 完成，exec 磁盘上的 /init");
    execv("/init", argv);
    logline("switch_root: exec /init 失败 errno=%d (%s)", errno, strerror(errno));
}

/* 后端探测：--list-devices 在新版引擎里不稳定，直接用「跑一次真实推理」当判据，
 * 能出 token 才算后端就绪，CPU/GPU 都适用。 */
#include <dirent.h>
#include <glob.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <ctype.h>

/* 当前在用的模型路径（引擎进程实际装载的那个）——/model 切换后要改它，
 * 否则下一轮 engine_ask 还会把旧路径当参数传进去（engine_start 复用端口时看不出差别） */
static char g_model_cur[420];

static int name_cmp(const void *a, const void *b)
{ return strcmp((const char *)a, (const char *)b); }

/* 第八十七轮：/model 选过的模型要跨重启记住。
 * 2 GB 小机器上用户切 0.5B 就是为了快，重启又回到 1.5B 等于把选择扔掉（预热还跟着装错模型）。
 * 偏好落在数据分区 /var/agent/model-pref（ext4，跨重启还在），一行一个完整路径。 */
#define MODEL_PREF "/var/agent/model-pref"

static void model_pref_save(const char *path)
{
    FILE *f = fopen(MODEL_PREF, "w");
    if (!f) { logline("模型偏好：写入 %s 失败 errno=%d", MODEL_PREF, errno); return; }
    fprintf(f, "%s\n", path);
    fflush(f); fsync(fileno(f));
    if (fclose(f) != 0) logline("模型偏好：关文件失败 errno=%d", errno);
    else logline("已记住模型选择：%s", path);
}

/* 收集所有可切换模型，顺序稳定（按完整路径排序），/model 的编号才对得上 */
static int collect_models(char (*out)[420], int cap)
{
    static const char *dirs[] = { "/models", "/opt/agentos/models", "/var/agent/models", "/tmp/models" };
    int n = 0;
    for (size_t i = 0; i < sizeof(dirs)/sizeof(dirs[0]); i++) {
        DIR *d = opendir(dirs[i]);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d)) && n < cap) {
            size_t l = strlen(e->d_name);
            if (!(l > 5 && !strcmp(e->d_name + l - 5, ".gguf"))) continue;
            snprintf(out[n], 420, "%s/%s", dirs[i], e->d_name);
            n++;
        }
        closedir(d);
    }
    qsort(out, n, 420, name_cmp);
    return n;
}

/* 开源模型源目录：/model add 先列 provider，再列 provider 下的 GGUF。
 * 只放已验证能直链下载的公开 URL；不把模型文件打进镜像，避免 ISO 默认 1.1 GB。 */
typedef struct {
    const char *file;
    const char *url;
    long bytes;
} model_offer_t;

typedef struct {
    const char *id;
    const char *name;
    const char *note;
    const model_offer_t *items;
    int n;
} model_provider_t;

static const model_offer_t g_hf_models[] = {
    { "qwen2.5-0.5b-instruct-q4_k_m.gguf",
      "https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/qwen2.5-0.5b-instruct-q4_k_m.gguf",
      491400032L },
    { "qwen2.5-1.5b-instruct-q4_k_m.gguf",
      "https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf",
      1117320736L },
    { "tinyllama-1.1b-chat-v1.0.Q4_K_M.gguf",
      "https://huggingface.co/TheBloke/TinyLlama-1.1B-Chat-v1.0-GGUF/resolve/main/tinyllama-1.1b-chat-v1.0.Q4_K_M.gguf",
      668788096L },
};

static const model_offer_t g_ms_models[] = {
    { "qwen2.5-0.5b-instruct-q4_k_m.gguf",
      "https://modelscope.cn/models/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/master/qwen2.5-0.5b-instruct-q4_k_m.gguf",
      491400032L },
    { "qwen2.5-1.5b-instruct-q4_k_m.gguf",
      "https://modelscope.cn/models/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/master/qwen2.5-1.5b-instruct-q4_k_m.gguf",
      1117320736L },
};

static const model_provider_t g_model_providers[] = {
    { "hf", "Hugging Face", "公开直链，免登录", g_hf_models, (int)(sizeof(g_hf_models)/sizeof(g_hf_models[0])) },
    { "ms", "ModelScope", "国内公开直链", g_ms_models, (int)(sizeof(g_ms_models)/sizeof(g_ms_models[0])) },
};

static const char *first_model(char *buf, size_t cap)
{
    /* 真实机器上模型可能在：initramfs 内 /models、安装后的 /opt/agentos/models、
     * 或者 MODELS 分区挂载点。逐个试，全部落空才报缺模型——否则会把"目录没挂上"
     * 误判成"没模型"，UI 停在推理中而串口一片寂静（本轮踩的就是这个）。 */
    static const char *dirs[] = { "/models", "/opt/agentos/models", "/var/agent/models", "/" };
    buf[0] = 0;
    /* 先看上次 /model 记住的选择；文件在但模型没了/残了才回退探测（不删偏好，留给用户排查） */
    {
        FILE *pf = fopen(MODEL_PREF, "r");
        if (pf) {
            char line[420]; line[0] = 0;
            if (fgets(line, sizeof(line), pf)) {
                char *nl = strchr(line, '\n'); if (nl) *nl = 0;
                char *cr = strchr(line, '\r'); if (cr) *cr = 0;
            }
            fclose(pf);
            if (line[0]) {
                struct stat st;
                if (stat(line, &st) == 0 && st.st_size > 1048576) {
                    logline("沿用上次选择的模型 %s（%.0f MB）", line, (double)st.st_size / 1048576.0);
                    snprintf(g_model_cur, sizeof(g_model_cur), "%s", line);
                    snprintf(buf, cap, "%s", line);
                    return buf;
                }
                logline("上次选择的模型 %s 不可用（不存在或疑似残缺）→ 回退探测", line);
            } else logline("模型偏好 %s 是空文件 → 回退探测", MODEL_PREF);
        }
    }
    for (size_t i = 0; i < sizeof(dirs)/sizeof(dirs[0]); i++) {
        DIR *d = opendir(dirs[i]);
        if (!d) { logline("model dir %s 打不开（errno）", dirs[i]); continue; }
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l > 5 && !strcmp(e->d_name + l - 5, ".gguf")) {
                snprintf(buf, cap, "%s/%s", dirs[i], e->d_name);
                break;
            }
        }
        closedir(d);
        if (buf[0]) {
            /* 已经通过 /model 切换过、且那个文件还在，就别让"第一条找到的模型"
             * 把当前模型改回去（/bench、对话都会走这里，否则状态栏和日志会骗人）。 */
            if (g_model_cur[0]) {
                struct stat st;
                if (stat(g_model_cur, &st) == 0 && st.st_size > 0) {
                    snprintf(buf, cap, "%s", g_model_cur);
                    return buf;
                }
                logline("当前模型 %s 已不可用，重新探测", g_model_cur);
                g_model_cur[0] = 0;
            }
            logline("模型 = %s", buf);
            { /* 大小必须进日志：0 字节的 gguf 也会被名字匹配上，引擎装载失败时
               * 只看"找到了"就会以为模型没问题（历史上 E204 的空文件就是这么来的） */
                struct stat st;
                if (stat(buf, &st) == 0)
                    logline("模型大小 = %.0f MB（%lld 字节）%s", (double)st.st_size / 1048576.0,
                            (long long)st.st_size, st.st_size > 1048576 ? "" : " !! 疑似残缺");
            }
            snprintf(g_model_cur, sizeof(g_model_cur), "%s", buf);
            return buf;
        }
        logline("model dir %s 里没有 .gguf", dirs[i]);
    }
    return NULL;
}

static void sanitize(char *s)   /* 去掉 
 与转义序列，串口才好看 */
{
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '\r') continue;
        if (*r == 0x1b) { while (*r && *r != 'm') r++; continue; }
        *w++ = *r;
    }
    *w = 0;
}

/* GPU 后端"看得见但用不了"（驱动版本/架构不匹配）时，退回 CPU 基线再来一次。
 * 宁可慢，也不能开不了机 —— 这是"所有物理机都能跑"的兜底。 */
static int backend_fallback_cpu(eng_proc_t *ep)
{
    const char *bp = getenv("GGML_BACKEND_PATH");
    if (!bp || !strstr(bp, "/backends/") || strstr(bp, "/base")) return 0;
    char base[256];
    snprintf(base, sizeof(base), "%.*s/base", (int)(strstr(bp, "/backends/") - bp + 9), bp);
    if (access(base, R_OK) != 0) return 0;
    logline("后端 %s 起不来 → 回退 CPU 基线 %s", bp, base);
    setenv("GGML_BACKEND_PATH", base, 1);
    /* 光改 GGML_BACKEND_PATH 没用：LD_LIBRARY_PATH 里排在前面的还是原来那个目录，
     * 链接器会照样把错变体的 libggml-cpu.so 载进来（等于没退）。两样一起改。 */
    { char lp[512];
      snprintf(lp, sizeof(lp), "%s:/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", base);
      setenv("LD_LIBRARY_PATH", lp, 1); }
    logline("LD_LIBRARY_PATH=%s", getenv("LD_LIBRARY_PATH"));
    engine_reap(ep);
    memset(ep, 0, sizeof(*ep));
    ep->master = -1;
    return 1;
}

/* ---- 后台探测（第五十五轮）----
 * E163 把探测挪到后端装配之后是对的，但那 5 s 直接压在开机主路径上：
 * interactive ready 从 5.4 s 变成 9.2 s。开机要的是"立刻能用"，探测只是"后端能不能出词"的
 * 健康结论，晚一点知道没关系 —— 于是 fork 一个子进程去探，结论写 /tmp/.probe，
 * 主循环空闲时读回来更新状态栏。实测（TCG）对话框 5.4 s 就出来，探测结论 ~10 s 到。 */
static int probe_backends(char *summary, size_t cap);   /* 定义在下面，这里先声明 */
#define PROBE_RESULT "/tmp/.probe"
static pid_t g_probe_pid;
static int g_probe_seen;
static int g_load_busy;                      /* 第八十六轮：提前声明，后端探测回调也要看"是否正在装载" */
static int g_ep_ready;                       /* 第九十轮：同样提前声明，探测回调要判断引擎是否已就绪 */
static void ui_status_idle(ui_state_t *s, const char *why);

static void probe_deferred_start(void)
{
    char model[320];
    if (!first_model(model, sizeof(model))) return;
    if (getenv("AGO_SKIP_PROBE")) return;
    unlink(PROBE_RESULT);
    pid_t pid = fork();
    if (pid == 0) {
        char sum[512] = {0};
        int n = probe_backends(sum, sizeof(sum));
        FILE *f = fopen(PROBE_RESULT, "w");
        if (f) { fprintf(f, "%d %s\n", n > 0 ? 1 : 0, sum); fclose(f); }
        _exit(0);
    }
    g_probe_pid = pid;
    if (pid > 0) logline("probe: 后台探测已启动 pid=%d（不再占开机时间）", (int)pid);
}

/* 主循环定期调用：子进程写好结论就收回来 */
static int probe_collect(ui_state_t *ui, fb_t *fb, text_t *tx, int have_font)
{
    if (g_probe_seen) return 1;
    FILE *f = fopen(PROBE_RESULT, "r");
    if (!f) return 0;
    int ok = 0; char sum[512] = {0};
    int r = fscanf(f, "%d %511[^\n]", &ok, sum);
    fclose(f);
    unlink(PROBE_RESULT);
    g_probe_seen = 1;
    if (r < 1) return 1;
    logline("backends(后台) n=%d [%s]", ok, sum);
    /* 第九十轮：预热/前台装载已经把引擎装好并写了 ready，探测子进程的结论只是
     * 它那一次尝试的快照；晚到时会把顶栏从 ready 盖回 loading、底栏盖回
     * "就绪 - 后端 CPU x4 - loading…"，用户看到的就是"装完了又变回装载中"。
     * 引擎已就绪时，以真实装载状态为准，不让探测结论覆盖 UI。 */
    if (g_ep_ready) {
        logline("probe: 引擎已就绪，忽略后台探测结论（不覆盖 ready）");
        return 1;
    }
    snprintf(ui->backend, sizeof(ui->backend), "%s", sum[0] ? sum : "-");
    if (g_load_busy) ui_status_idle(ui, NULL);
    else ui_set_status(ui, "就绪 - 后端 %s", sum[0] ? sum : "-");
    if (have_font) ui_render(fb, tx, ui);
    return 1;
}

static int probe_backends(char *summary, size_t cap)
{
    char model[320];
    if (!first_model(model, sizeof(model))) { snprintf(summary, cap, "no-model"); return 0; }
    eng_proc_t ep; char out[512] = {0};
    /* 健康检查只跑 1 个 token：这不是性能测试，是要证明后端真的能出词。
     * 8 个 token 在 TCG 虚拟机里要等好几分钟，没必要。 */
    if (getenv("AGO_SKIP_PROBE")) { snprintf(summary, cap, "probe-skipped"); return 1; }
    if (remote_current()) { snprintf(summary, cap, "remote-provider %s（跳过本地探测）", remote_current()); return 1; }
    /* 开机探测必须**有上限**：实测 UEFI 冷启动时 TCG 里首个 token 要等 44.8s，
     * 而它把"开机即对话框"整个卡在后面（interactive ready 从 1.2s 拖到 46.7s）。
     * 现在默认只等 5s（AGO_PROBE_WAIT 可调），超时就先放行，引擎在后台继续装载，
     * 用户第一次提问时 engine_ask 会接着等。真机 GPU 上 0.5B 装完不到 2s，
     * 5s 足够证明后端能出词；TCG 纯模拟慢是模拟器的事，不该让开机对话框陪等。 */
    const char *pw = getenv("AGO_PROBE_WAIT");
    long probe_ms = pw ? atol(pw) : 5000;
    if (probe_ms < 1000) probe_ms = 1000;
    logline("probe engine (1 token, 上限 %ld ms)…", probe_ms);
    int n = engine_ask(&ep, model, "hi", 1, 4, out, sizeof(out), probe_ms);
    logline("probe done n=%d", n);
    int timed_out = (n <= 0) && strstr(out, "超时");
    if (timed_out)
        logline("probe %ld ms 内没出词，先放行（引擎后台继续装载，首次提问会再等）", probe_ms);
    if (n <= 0 && !timed_out && backend_fallback_cpu(&ep)) {
        logline("retry with CPU baseline…");
        n = engine_ask(&ep, model, "hi", 1, 4, out, sizeof(out), probe_ms);
        logline("probe retry n=%d", n);
    }
    if (n <= 0 && !timed_out) {
        /* 引擎自己也会说话：把 /tmp/.srv.log 尾部抖出来，别只留一句 engine-fail */
        FILE *rf = fopen("/tmp/.srv.log", "r");
        char rl[200]; int rn = 0;
        while (rf && fgets(rl, sizeof(rl), rf)) {
            rl[strcspn(rl, "\n")] = 0;
            if (!rl[0]) continue;
            logline("  srv!| %.170s", rl);
            if (++rn >= 8) break;
        }
        if (rf) fclose(rf);
        if (!rn) logline("  srv!| /tmp/.srv.log 为空（引擎可能连 exec 都没到）");
    }
    int nthr = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (nthr < 1) nthr = 1;
    for (char *p = out; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    if (n > 0) { snprintf(summary, cap, "CPU x%d - ready", nthr); return 1; }
    /* 超时不是"引擎坏了"：只是 CPU 慢/在纯模拟里模型还没装完。此时绝不能标 engine-fail
     * 把后端判死（第四十三轮 arm64 实测：UEFI+GRUB 冷启动，引擎要 41.5s 才出词，
     * 5s 上限下被误判 engine-fail）。报"后台装载中"，首个提问继续等 AGO_ASK_WAIT。 */
    if (timed_out) { snprintf(summary, cap, "CPU x%d - loading（后台装载中，首个提问继续等）", nthr); return 1; }
    snprintf(summary, cap, "engine-fail n=%d exit=%d raw=%d %.160s", n, g_eng_status, g_eng_raw, out);
    {   /* 引擎起不来时把服务端日志抖到串口，否则只能瞎猜 */
        FILE *sf = fopen("/tmp/.srv.log", "r");
        char sl[200]; int sn = 0;
        while (sf && fgets(sl, sizeof(sl), sf)) { logline("  srv| %s", sl); if (++sn > 12) break; }
        if (sf) fclose(sf);
        logline("  srv| (end, %d 行)", sn);
    }
    FILE *df = fopen("/tmp/.eng", "r");
    char dl[256]; int dn = 0;
    while (df && fgets(dl, sizeof(dl), df) && dn < 12) {
        size_t l3 = strlen(dl);
        while (l3 && (dl[l3-1] == '\n' || dl[l3-1] == ' ')) dl[--l3] = 0;
        if (l3) { logline("  eng| %s", dl); dn++; }
    }
    if (df) fclose(df);
    return 0;
}

/* 后端目录里真的有可加载的库才算数（防止路径存在但库没打进去） */
/* 键盘/显示相关的驱动在 Debian 内核里大半是模块（=m），必须按依赖顺序 insmod：
 * usb-common → usbcore → xhci_hcd → xhci_pci → hid → usbhid；evdev 单独一个。
 * PS/2（i8042 + atkbd）和 VESA framebuffer 是内建的，不需要模块。 */

/* 用内核 uinput 造一块虚拟键盘，把键真正"按"下去。
 * 用途：在虚拟机/无物理键盘的机器上验证 evdev→键码→输入法 整条链路，
 * 事件是内核投递的，不是程序里直接改 UI 状态。 */
/* 在新设备出现在 /dev/input 后，按名字找到它的 event 结点 */
static const char *find_input_by_name(const char *want)
{
    static char path[64];
    glob_t g;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) return NULL;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        int fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        char name[80] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        close(fd);
        if (strstr(name, want)) { snprintf(path, sizeof(path), "%s", g.gl_pathv[i]); globfree(&g); return path; }
    }
    globfree(&g);
    return NULL;
}

static int vkbd_dev_open(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) { logline("vkbd: /dev/uinput 打不开 errno=%d", errno); return -1; }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    /* 必须把用到的键码都声明上：字母键码不连续（n=49 就不在 1..32 里），
     * 没声明的事件会被 uinput 直接丢掉 */
    for (int k = 1; k <= 255; k++) ioctl(fd, UI_SET_KEYBIT, k);

    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209; us.id.product = 0x0001;
    snprintf(us.name, sizeof(us.name), "AgentOS Virtual Keyboard");
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        logline("vkbd: 创建设备失败 errno=%d", errno); close(fd); return -1;
    }
    /* 等结点出现在 /dev/input（devtmpfs 是异步建节点的） */
    for (int i = 0; i < 40 && !find_input_by_name("AgentOS Virtual Keyboard"); i++) usleep(50000);
    return fd;
}

/* 逐个键码按下+抬起，中间带 SYN，和真键盘产生的序列一致 */
static void vkbd_emit(int fd, const char *spec)
{
    char buf[512]; snprintf(buf, sizeof(buf), "%s", spec);
    char *save = NULL;
    for (char *tk = strtok_r(buf, " ,", &save); tk; tk = strtok_r(NULL, " ,", &save)) {
        int codes[32]; int nc = 0;
        if (!strcmp(tk, "spc")) codes[nc++] = KEY_SPACE;
        else if (!strcmp(tk, "enter")) codes[nc++] = KEY_ENTER;
        else if (!strcmp(tk, "bs")) codes[nc++] = KEY_BACKSPACE;
        else {                                  /* 连续字母按"一次一键"拆开 */
            for (const char *c = tk; *c && nc < 32; c++) {
                int k = input_char_key(*c);
                if (k) codes[nc++] = k;
            }
        }
        for (int ci = 0; ci < nc; ci++) {
        int code = codes[ci];
        if (!code) continue;
        struct input_event ev[4];
        memset(ev, 0, sizeof(ev));
        ev[0].type = EV_KEY; ev[0].code = code; ev[0].value = 1;
        ev[1].type = EV_SYN; ev[1].code = SYN_REPORT; ev[1].value = 0;
        ev[2].type = EV_KEY; ev[2].code = code; ev[2].value = 0;
        ev[3].type = EV_SYN; ev[3].code = SYN_REPORT; ev[3].value = 0;
        write(fd, ev, sizeof(ev));
        usleep(30000);
        }
    }
    logline("vkbd: 已注入 %s", spec);
}

/* 内核模块加载：按 modules.dep 递归解依赖，不写死顺序。
 * 早先手写 insmod 顺序在 virtio_pci 上翻车（缺 virtio_pci_modern_dev/legacy_dev → unknown symbol），
 * 说明依赖必须由 dep 文件决定，而不是靠人记住。 */
static char *g_dep;
static int g_dep_loaded, g_mod_ok, g_mod_total;

static void dep_load(void)
{
    if (g_dep_loaded) return;
    g_dep_loaded = 1;
    struct utsname u;
    if (uname(&u) != 0) return;
    char p[256];
    snprintf(p, sizeof(p), "/lib/modules/%s/modules.dep", u.release);
    FILE *f = fopen(p, "r");
    if (!f) { logline("modules.dep 不存在（%s）", p); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return; }
    g_dep = malloc((size_t)n + 1);
    if (g_dep && fread(g_dep, 1, (size_t)n, f) == (size_t)n) g_dep[n] = 0;
    else { free(g_dep); g_dep = NULL; }
    fclose(f);
}

static int mod_is_loaded(const char *file)
{
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    char name[64];
    snprintf(name, sizeof(name), "%s", base);
    char *dot = strstr(name, ".ko");
    if (dot) dot[0] = 0;
    /* 模块名里的 '-' 在 /sys/module 下是 '_' */
    for (char *c = name; *c; c++) if (*c == '-') *c = '_';
    char sysp[128];
    snprintf(sysp, sizeof(sysp), "/sys/module/%s", name);
    return access(sysp, F_OK) == 0;
}

/* file 形如 "drivers/block/virtio_blk.ko"；返回 1=可用（已加载或加载成功） */
static int load_module(const char *file, int depth)
{
    if (depth > 6) return 0;
    if (mod_is_loaded(file)) return 1;
    struct utsname u;
    if (uname(&u) != 0) return 0;
    char path[256];
    snprintf(path, sizeof(path), "/lib/modules/%s/kernel/%s", u.release, file);
    if (access(path, R_OK) != 0) return 0;          /* 镜像里没这个模块：交给上层报缺 */

    dep_load();
    if (g_dep) {
        char key[300];
        snprintf(key, sizeof(key), "kernel/%s:", file);
        char *line = strstr(g_dep, key);
        if (line) {
            char *nl = strchr(line, '\n');
            char buf[1024];
            size_t ln = nl ? (size_t)(nl - line) : strlen(line);
            if (ln >= sizeof(buf)) ln = sizeof(buf) - 1;
            memcpy(buf, line, ln); buf[ln] = 0;
            char *save = NULL;
            for (char *tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
                if (strstr(tok, "kernel/") == tok) {
                    char rel[256];
                    snprintf(rel, sizeof(rel), "%s", tok + 7);   /* 去掉 "kernel/" */
                    load_module(rel, depth + 1);
                }
            }
        }
    }
    if (mod_is_loaded(file)) return 1;
    char cmd[420];
    snprintf(cmd, sizeof(cmd), "insmod %s >/tmp/.mod 2>&1", path);
    system(cmd);
    if (mod_is_loaded(file)) return 1;
    FILE *mf = fopen("/tmp/.mod", "r");
    char ml[200] = "?";
    if (mf) { if (!fgets(ml, sizeof(ml), mf)) ml[0] = 0; fclose(mf); ml[strcspn(ml, "\n")] = 0; }
    unlink("/tmp/.mod");
    logline("module %s FAILED: %.160s", file, ml);
    return 0;
}

static void load_kernel_modules(void)
{
    static const char *want[] = {
        "drivers/input/evdev.ko", "drivers/input/misc/uinput.ko",
        /* FAT32 数据分区（/var/agent 落盘）。
         * 内核 CONFIG_NLS_DEFAULT="utf8" 而 CONFIG_NLS_UTF8=m：nls_utf8 没加载时
         * vfat 的 mount 直接 EINVAL（本轮实测 errno=22），不是分区坏了 */
        "fs/fat/fat.ko", "fs/fat/vfat.ko", "fs/nls/nls_utf8.ko", "fs/nls/nls_cp437.ko",
        /* ext4 开了 metadata_csum，没有 crc32c 驱动会报
         * "EXT4-fs: Cannot load crc32c driver" 而挂载失败（本轮实测） */
        /* 顺序有讲究：crc32c 的两条"提供者"必须先注册，libcrc32c 再去拿 shash。
         * 之前 libcrc32c 排在最前面，insmod 报 unknown symbol（本轮实测），
         * ext4 的 metadata_csum 就只能靠后面加载的 crc32c-intel 顶上。 */
        "crypto/crc32c_generic.ko", "crypto/crc32_generic.ko",
        "arch/x86/crypto/crc32c-intel.ko", "lib/libcrc32c.ko",
        "fs/mbcache.ko", "fs/jbd2/jbd2.ko", "fs/ext4/ext4.ko",
        /* 6.1 里 hid.ko 只是核心，真正把 USB HID 键鼠绑成 input 设备的是 hid-generic.ko：
         * 少了它，usb-kbd 插着也看不到 /dev/input/event*（本轮实测就是这个） */
        "drivers/hid/hid.ko", "drivers/hid/hid-generic.ko", "drivers/hid/usbhid/usbhid.ko",
        "drivers/usb/host/xhci-hcd.ko", "drivers/usb/host/xhci-pci.ko",
        "drivers/usb/host/ehci-hcd.ko", "drivers/usb/host/ehci-pci.ko",
        /* 存储：装机器要看见 SATA/NVMe 盘与 virtio 盘 */
        "drivers/ata/libata.ko", "drivers/ata/libahci.ko", "drivers/ata/ahci.ko",
        /* PATA/IDE 控制器：真机和 QEMU if=ide 上 root 盘就挂在这上面，
         * 少这一个模块的表现是"squashfs 根找不到"——/sys/block 里连 sda 都没有 */
        "drivers/ata/ata_piix.ko", "drivers/ata/ata_generic.ko",
        /* U 盘装的系统/U 盘介质：scsi 磁盘 + USB 存储桥 */
        "drivers/scsi/sd_mod.ko", "drivers/usb/storage/usb-storage.ko", "drivers/usb/storage/uas.ko",
        "drivers/virtio/virtio_pci.ko", "drivers/block/virtio_blk.ko",
        "drivers/nvme/host/nvme-core.ko", "drivers/nvme/host/nvme.ko",
        /* 安装介质：光驱 + iso9660 */
        "drivers/scsi/sr_mod.ko", "fs/isofs/isofs.ko",
        /* 磁盘上的 squashfs 根（后续版本用） */
        "fs/squashfs/squashfs.ko", "drivers/block/loop.ko",
        /* 网卡：装机后要能联网 /pull 模型。覆盖 QEMU/KVM(virtio)、云主机(ena/hv_netvsc)、
         * 消费级主板(Realtek RTL8168)、服务器(Intel e1000e/igb/ixgbe)、USB 网卡 */
        "drivers/net/ethernet/intel/e1000/e1000.ko",
        "drivers/net/ethernet/intel/e1000e/e1000e.ko",
        "drivers/net/ethernet/intel/igb/igb.ko",
        "drivers/net/ethernet/intel/ixgbe/ixgbe.ko",
        "drivers/net/ethernet/realtek/r8169.ko",
        "drivers/net/ethernet/realtek/8139too.ko",
        "drivers/net/virtio_net.ko",
        "drivers/net/ethernet/amazon/ena/ena.ko",
        "drivers/net/hyperv/hv_netvsc.ko",
        "drivers/net/usb/usbnet.ko",
        /* 帧缓冲：VESA/EFI framebuffer 是内建的，但 BIOS 直启（-kernel / 无 GRUB VBE 设置）
         * 根本没有 VBE 模式，内建 vesafb 什么都拿不到，只能离屏。QEMU stdvga(=Bochs VBE)、
         * 以及后续真机 DRM 显卡走的是 drm + bochs 这条模块路径，加载后才有 /dev/fb0。
         * 依赖顺序交给 modules.dep 递归（这里是显式列出，便于日志核对） */
        "drivers/gpu/drm/drm.ko", "drivers/gpu/drm/drm_kms_helper.ko",
        "drivers/gpu/drm/ttm/ttm.ko", "drivers/gpu/drm/drm_ttm_helper.ko",
        "drivers/gpu/drm/drm_vram_helper.ko", "drivers/gpu/drm/tiny/bochs.ko",
        NULL
    };
    struct utsname u0;
    if (uname(&u0) != 0) return;
    int total = 0, ok = 0;
    /* 清单来源：优先读 initramfs 里的 /kmod-want.txt（05c 从 scripts/kmod-want.txt 装进来的），
     * 只有读不到时才用上面的内置表。否则"脚本加了模块、init 不知道"这类漏加载会反复发生
     * （上一轮 virtio-gpu 就漏了：模块在 initrd 里、init 根本没去 insmod）。 */
    FILE *wl = fopen("/kmod-want.txt", "r");
    if (wl) {
        char name[200];
        while (fgets(name, sizeof(name), wl)) {
            name[strcspn(name, "\r\n")] = 0;
            if (!name[0] || name[0] == '#') continue;
            char rel[256];
            snprintf(rel, sizeof(rel), "%s.ko", name);
            char path[300];
            snprintf(path, sizeof(path), "/lib/modules/%s/kernel/%s", u0.release, rel);
            if (access(path, R_OK) != 0 && !mod_is_loaded(rel)) continue;
            total++;
            if (load_module(rel, 0)) { ok++; logline("module %s ok", rel); }
            else                     logline("module %s 不可用", rel);
        }
        fclose(wl);
        logline("模块清单 /kmod-want.txt（与 scripts/kmod-want.txt 同源）");
    } else
    for (int i = 0; want[i]; i++) {
        char path[256];
        snprintf(path, sizeof(path), "/lib/modules/%s/kernel/%s", u0.release, want[i]);
        if (access(path, R_OK) != 0 && !mod_is_loaded(want[i])) continue;
        total++;
        if (load_module(want[i], 0)) { ok++; logline("module %s ok", want[i]); }
        else                          logline("module %s 不可用", want[i]);
    }
    if (total) logline("modules %d/%d loaded", ok, total);
    else       logline("modules none in image（PS/2 & VESA 仍可用）");
}

static int dir_lib_count(const char *d)
{
    DIR *dp = opendir(d);
    if (!dp) return 0;
    struct dirent *e; int n = 0;
    while ((e = readdir(dp))) {
        if (!strncmp(e->d_name, "lib", 3) && strstr(e->d_name, ".so")) n++;
    }
    closedir(dp);
    return n;
}

/* 把一段 UTF-8（一个候选词或一个字符）拼进输入行 */
/* 第六十一轮：UTF-8 前后移一个"完整字符"（别把中文/emoji 切半） */
static size_t u8_prev(const char *b, size_t i)
{
    if (i == 0) return 0;
    i--;
    while (i > 0 && ((unsigned char)b[i] & 0xC0) == 0x80) i--;
    return i;
}
static size_t u8_next(const char *b, size_t i)
{
    size_t l = strlen(b);
    if (i >= l) return l;
    i++;
    while (i < l && ((unsigned char)b[i] & 0xC0) == 0x80) i++;
    return i;
}

/* 第六十五轮：按"词"移动/删除（Ctrl+Left/Right、Ctrl+W、Alt+B/F）。
 * 与 readline 同口径：从左往右先跳过非字母数字，再跳过字母数字。 */
static int word_char(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c >= 0x80;
}
static size_t word_prev(const char *b, size_t i)
{
    while (i > 0 && !word_char((unsigned char)b[i-1])) i--;
    while (i > 0 && word_char((unsigned char)b[i-1])) i--;
    return i;
}
static size_t word_next(const char *b, size_t i)
{
    size_t l = strlen(b);
    while (i < l && !word_char((unsigned char)b[i])) i++;
    while (i < l && word_char((unsigned char)b[i])) i++;
    return i;
}
/* 第六十五轮：Tab = 历史前缀补全。从最近一条输入往回找"以当前输入开头"的那条，
 * 把剩下的部分补上（readline 的 history-search 行为）。没有匹配就什么都不做并记日志，
 * 不瞎补 —— 补错一个字符比不补更烦。 */
static int tab_complete(ui_state_t *s)
{
    char cur[256];
    snprintf(cur, sizeof(cur), "%s", s->input);
    if (!cur[0]) return 0;
    for (int i = s->hist.n - 1; i >= 0; i--) {
        const char *t = s->hist.text[i];
        const char *p = strstr(t, "> ");
        if (!p) continue;
        p += 2;
        if ((int)strlen(p) <= (int)strlen(cur)) continue;
        if (strncmp(p, cur, strlen(cur))) continue;
        snprintf(s->input, sizeof(s->input), "%s", p);
        s->icur = (int)strlen(s->input);
        logline("Tab 补全 \"%s\" -> \"%s\"（历史第 %d 条）", cur, s->input, i);
        return 1;
    }
    logline("Tab 无匹配（input=\"%s\"，历史 %d 条）", cur, s->hist.n);
    return 0;
}

/* 第七十轮：OS 内剪贴板。之前整个系统没有剪贴板 —— 复制一段答案只能靠眼睛重抄，
 * Ctrl+C 在空闲态只会"作废本行输入"。Ctrl/Alt 键位已经在 65 轮打通，这里补语义：
 *   Ctrl+C 空闲态 = 复制（输入行有字就复制输入行，没有就复制历史最后一行）
 *   Ctrl+X = 剪切当前输入行
 *   Ctrl+V = 把剪贴板插到光标处（UTF-8 整串插入，不切半） */
static char g_clip[4096];
static int  g_clip_len;

static void clip_put(const char *t, size_t n)
{
    if (n > sizeof(g_clip)) n = sizeof(g_clip);
    memcpy(g_clip, t, n);
    g_clip_len = (int)n;
}

static void push_utf8(ui_state_t *s, const char *u)
{
    size_t l = strlen(s->input), add = strlen(u);
    if (l + add >= sizeof(s->input)) return;
    /* 插在光标处，而不是永远接在末尾 —— 否则"左右键 + 打字"插不进去 */
    size_t cur = (size_t)(s->icur < 0 ? 0 : s->icur);
    if (cur > l) cur = l;
    memmove(s->input + cur + add, s->input + cur, l - cur + 1);
    memcpy(s->input + cur, u, add);
    s->icur = (int)(cur + add);
}

static void eng_log_bridge(const char *m) { logline("[engine] %s", m); }

extern eng_proc_t g_ep;         /* 定义在 tasks.c（子 agent 也要用它），这里只声明 */

/* ---------------- 斜杠命令 ----------------
 * 之前 UI 上挂着 /model /pull 这些提示，但代码里一条都没实现（只是启动那句问候语里的文字），
 * 说"输入 /pull 下载"而按下去没反应，比不写更糟。这里把命令真的做出来：
 *   /model            列出 /models 与 /var/agent/models 里的 *.gguf（带 MB 大小）
 *   /pull <url>       用镜像自带 busybox wget 真下载到 /var/agent/models，校验 GGUF 魔数
 *   /devices          列出 /dev/input/event* 的按键/指针设备
 *   /clear            清空对话历史
 *   /bench            跑一次 32 token 生成，报真实 tok/s
 * 判据一律取现场事实（文件大小、魔数、时间差），不做"假设它会成功"的报喜。
 */
static double file_mb(const char *p)
{
    struct stat st;
    return (stat(p, &st) == 0 && st.st_size > 0) ? (double)st.st_size / 1048576.0 : 0.0;
}

static int cmd_list_models_dir(ui_state_t *s, const char *dir, const char *tag)
{
    int n = 0;
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *e;
    while ((e = readdir(dp))) {
        if (strstr(e->d_name, ".gguf") != e->d_name + strlen(e->d_name) - 5) continue;
        char p[420], line[240];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        snprintf(line, sizeof(line), "AI> %s %s (%.0f MB)", tag, e->d_name, file_mb(p));
        ui_hist_add(s, line, C_TEXT);
        n++;
    }
    closedir(dp);
    return n;
}

/* 第八十三轮：暂存按 URL 指纹分目录。
 * 第八十一轮的暂存是 `<dir>/.pulltmp/<文件名>`——文件名取自 URL 末段，不同 URL 同名文件
 * （/a/model.gguf 和 /b/model.gguf）会落进同一个暂存文件，第二次 /pull 拿第一次的残片
 * 去 Range 续传，拼成一个"头部合法、长度也够、内容半真半假"的文件；size==Content-Length
 * 和 GGUF 魔数都挡不住这种。这里给 URL 算 64 位 FNV-1a 指纹做子目录，并在旁边记下 URL
 * 原串二次核对（指纹撞车或人为改目录都能发现，发现就清掉不让它继续续）。 */
static void pull_fp(const char *url, char *out)
{
    unsigned long long h = 1469598103934665603ULL;
    for (const char *c = url; *c; c++) {
        h ^= (unsigned char)*c;
        h *= 1099511628211ULL;
    }
    snprintf(out, 17, "%016llx", h);
}


/* 第八十九轮：暂存总量上限。
 * 84 轮只按"7 天没动"回收，一台 1.9 GB 数据分区的机器如果反复拉大模型失败，
 * 几个半截文件就能把 /var/agent 吃满（历史、偏好、模型目录全在同一分区）。
 * 这里按总量回收：除当前这条 URL 的指纹目录外，超上限就从最旧的开始删；
 * 当前那条永远不动，不能把正在续传的文件删掉。 */
static long dir_bytes(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return 0;
    long sum = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char p[600]; struct stat st;
        snprintf(p, sizeof(p), "%s/%s", path, de->d_name);
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) sum += (long)st.st_size;
    }
    closedir(d);
    return sum;
}

typedef struct { char path[600]; long size; time_t mtime; } stage_ent_t;

static int stage_ent_cmp(const void *a, const void *b)
{
    const stage_ent_t *x = a, *y = b;
    return (x->mtime < y->mtime) ? -1 : (x->mtime > y->mtime);
}

static void stage_reclaim(const char *tmpd, const char *cur_fp)
{
    const char *e = getenv("AGO_STAGE_MAX_MB");
    long cap_mb = e ? atol(e) : 1024;
    if (cap_mb <= 0) return;
    long cap = cap_mb * 1048576L;

    DIR *pd = opendir(tmpd);
    if (!pd) return;
    stage_ent_t ents[64]; int n = 0; long total = 0;
    struct dirent *de;
    while ((de = readdir(pd)) && n < (int)(sizeof(ents) / sizeof(ents[0]))) {
        if (de->d_name[0] == '.') continue;
        if (cur_fp && strcmp(de->d_name, cur_fp) == 0) continue;   /* 正在续传的这条不参与回收 */
        snprintf(ents[n].path, sizeof(ents[n].path), "%s/%s", tmpd, de->d_name);
        struct stat st;
        if (stat(ents[n].path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        ents[n].size = dir_bytes(ents[n].path);
        ents[n].mtime = st.st_mtime;
        total += ents[n].size;
        n++;
    }
    closedir(pd);
    if (total <= cap) return;

    qsort(ents, n, sizeof(ents[0]), stage_ent_cmp);
    long before = total;
    for (int i = 0; i < n && total > cap; i++) {
        char cmd[700];
        snprintf(cmd, sizeof(cmd), "/bin/busybox rm -rf '%s' 2>/dev/null", ents[i].path);
        if (system(cmd) == 0) {
            total -= ents[i].size;
            logline("pull: 暂存超上限（%ld MB > %ld MB），回收最旧 %s（%ld MB）",
                    before / 1048576, cap_mb, ents[i].path, ents[i].size / 1048576);
        }
    }
    if (total > cap)
        logline("pull: 暂存回收后仍 %ld MB（> %ld MB），当前这条不动，继续下载但注意分区余量",
                total / 1048576, cap_mb);
}

static void cmd_pull(ui_state_t *s, const char *url, const char *dir)
{
    if (!url[0]) { ui_hist_add(s, "AI> 用法：/pull <gguf 的 http(s) 地址>", C_WARN); return; }
    const char *base = strrchr(url, '/');
    base = base ? base + 1 : url;
    if (!base[0]) { ui_hist_add(s, "AI> URL 里没有文件名", C_WARN); return; }

    /* 先下到暂存目录，验过 GGUF 魔数再搬进模型目录——不留半截文件、不把 HTML 错误页当模型 */
    char tmpd[440], dst[460], staged[560], cmd[900], line[300], cwd[512], fp[17];
    pull_fp(url, fp);
    snprintf(tmpd, sizeof(tmpd), "%s/.pulltmp", dir);
    snprintf(dst,  sizeof(dst),  "%s/%s", dir, base);
    snprintf(staged, sizeof(staged), "%s/%s/%s", tmpd, fp, base);
    snprintf(cmd, sizeof(cmd), "/bin/busybox mkdir -p '%s' '%s' 2>/dev/null", dir, tmpd);
    (void)system(cmd);
    /* 只读根（没挂数据分区时 /var 是 squashfs）写不进去，就退到 /tmp——不静默失败，
     * 也不假装下到模型目录，落点由日志和界面说清楚。 */
    char dirbuf[440]; snprintf(dirbuf, sizeof(dirbuf), "%s", dir);
    if (access(dir, W_OK) != 0) {
        snprintf(dirbuf, sizeof(dirbuf), "/tmp/models");
        snprintf(tmpd, sizeof(tmpd), "%s/.pulltmp", dirbuf);
        snprintf(dst, sizeof(dst), "%s/%s", dirbuf, base);
        snprintf(staged, sizeof(staged), "%s/%s/%s", tmpd, fp, base);
        snprintf(cmd, sizeof(cmd), "/bin/busybox mkdir -p '%s' '%s' 2>/dev/null", dirbuf, tmpd);
        (void)system(cmd);
        logline("pull: %s 不可写，改用 %s", dir, dirbuf);
    }
    /* 第八十三轮：指纹子目录建好，记下 URL 原串；对不上就清残片，绝不让两个来源拼一个文件 */
    char fdir[520], uf[600], uold[600];
    struct stat lg;
    snprintf(fdir, sizeof(fdir), "%s/%s", tmpd, fp);
    snprintf(cmd, sizeof(cmd), "/bin/busybox mkdir -p '%s' 2>/dev/null", fdir);
    (void)system(cmd);
    snprintf(uf, sizeof(uf), "%s/url", fdir);
    FILE *ufr = fopen(uf, "r");
    if (!ufr && stat(staged, &lg) == 0 && S_ISREG(lg.st_mode)) {
        /* 有残片却没有 URL 记录：来源不明（旧版本迁移/人为删除），不敢续 */
        logline("pull: 暂存 %ld 字节但没有 URL 记录，清掉重下", (long)lg.st_size);
        unlink(staged);
    }
    if (ufr) {
        char pu[560] = "";
        if (!fgets(pu, sizeof(pu), ufr)) pu[0] = 0;
        fclose(ufr);
        pu[strcspn(pu, "\r\n")] = 0;
        if (strcmp(pu, url) != 0) {
            logline("pull: 暂存 URL 不符（记录 %s），清掉重下", pu[0] ? pu : "(空)");
            unlink(staged);
        }
    }
    FILE *ufw = fopen(uf, "w");
    if (ufw) { fprintf(ufw, "%s\n", url); fflush(ufw); fsync(fileno(ufw)); fclose(ufw); }
    /* 旧版 `/` 扁平的 .pulltmp/<文件名> 没有 URL 记录，来源不明，留着只会被误续 */
    snprintf(uold, sizeof(uold), "%s/%s", tmpd, base);
    if (strcmp(uold, staged) != 0 && stat(uold, &lg) == 0 && S_ISREG(lg.st_mode)) {
        logline("pull: 清掉旧版扁平暂存 %s（%ld 字节，来源不明）", uold, (long)lg.st_size);
        unlink(uold);
    }
    /* 第八十四轮：过期暂存回收。失败的暂存按设计要留着续传，但没人回收就会一直吃
     * /var/agent（整盘才 1.9 GB）。7 天没动过的指纹目录直接删，当前这条不动。 */
    DIR *pd = opendir(tmpd);
    if (pd) {
        struct dirent *de;
        time_t now = time(NULL);
        while ((de = readdir(pd))) {
            char op[560]; struct stat os;
            if (de->d_name[0] == '.' || strcmp(de->d_name, fp) == 0) continue;
            snprintf(op, sizeof(op), "%s/%s", tmpd, de->d_name);
            if (stat(op, &os) != 0 || !S_ISDIR(os.st_mode)) continue;
            if (os.st_mtime > 0 && now > os.st_mtime && (long)(now - os.st_mtime) > 7L * 86400L) {
                snprintf(cmd, sizeof(cmd), "/bin/busybox rm -rf '%s' 2>/dev/null", op);
                if (system(cmd) == 0)
                    logline("pull: 回收过期暂存 %s（%ld 天未动）", de->d_name,
                            (long)((now - os.st_mtime) / 86400));
            }
        }
        closedir(pd);
    }
    stage_reclaim(tmpd, fp);
    /* 第八十一轮：断点续传。之前这里是 unlink(staged)——断一次网，已下的几百 MB 直接扔，
     * 慢网/大模型上等于从头再来。现在保留暂存文件，下次 /pull 用 curl -C - 接着要。 */
    struct stat have_st;
    long have = 0;
    if (stat(staged, &have_st) == 0 && S_ISREG(have_st.st_mode)) have = (long)have_st.st_size;
    if (have > 0) logline("pull: 发现暂存 %s 已有 %ld 字节，尝试续传", staged, have);

    /* 下载策略：有 vendor curl 就用它（https 也能下，CA 在 /etc/ssl/certs）；
     * 没有就走内置 HTTP 客户端（只 http://）。镜像自带 busybox wget 在本 guest 必 SIGSEGV（账本 E65），不用。 */
    long t0 = (long)ETICK();
    long got = 0;
    int rc = -1;
    const char *curl = "/opt/agentos/bin/curl";
    /* 第八十轮：大模型会真把盘塞满（/var/agent 只有 1.85 GB，/tmp 只有 256 MB），
     * 下到一半 ENOSPC 会留半截文件并让引擎/任务一起受影响。先 HEAD 问大小，
     * 剩余空间不够（预留 64 MB）就直接拒绝并报数字，别等到写满才失败。 */
    long want = 0;
    if (access(curl, X_OK) == 0) {
        snprintf(cmd, sizeof(cmd), "%s -fsSIL --max-time 10 -o /tmp/.pullhead '%s' 2>/dev/null", curl, url);
        if (system(cmd) == 0) {
            FILE *hf = fopen("/tmp/.pullhead", "r");
            if (hf) {
                char hl[400];
                /* -L 会把 302 和最终 CDN 两段头都打出来；必须取**最后**一个
                 * content-length。HF 的 302 响应是 1114 字节，先命中它就会把
                 * 469 MB 模型误判成 1 KB，下载完整文件反而报“不完整”。 */
                while (fgets(hl, sizeof(hl), hf)) {
                    if (!strncasecmp(hl, "content-length:", 15)) {
                        want = atol(hl + 15);
                    }
                }
                fclose(hf);
            }
        }
    }
    if (want > 0) {
        long need = want - have;
        if (need < 0) need = 0;
        struct statvfs vfs;
        unsigned long long avail = 0;
        if (statvfs(dirbuf, &vfs) == 0)
            avail = (unsigned long long)vfs.f_bavail * (unsigned long long)vfs.f_frsize;
        if (avail && avail < (unsigned long long)need + (64ULL << 20)) {
            snprintf(line, sizeof(line), "AI> 空间不足：要 %.1f MB，%s 只剩 %.1f MB（去掉 -- 换成小一号的量化）",
                     (double)want / 1048576.0, dirbuf, (double)avail / 1048576.0);
            ui_hist_add(s, line, C_WARN);
            logline("pull SPACE REFUSE url=%s want=%ld avail=%llu dir=%s", url, want, avail, dirbuf);
            return;
        }
        logline("pull precheck size=%ld have=%ld avail_ok dir=%s", want, have, dirbuf);
    }
    if (access(curl, X_OK) == 0) {
        if (have > 0 && want > 0 && have >= want) {
            /* 早就下满了，只是上次没验成：跳过网络直接验 */
            logline("pull: 暂存已完整（%ld/%ld），跳过下载", have, want);
            rc = 0;
        } else if (have > 0 && want > 0) {
            snprintf(cmd, sizeof(cmd), "%s -fsSL -C - --connect-timeout 20 -o '%s' '%s' 2>/tmp/.pull", curl, staged, url);
            rc = system(cmd);
            int st_rc = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
            struct stat cs;
            if (stat(staged, &cs) == 0) got = (long)cs.st_size;
            logline("pull resume via curl from=%ld rc=%d bytes=%ld", have, st_rc, got);
            if (st_rc == 33 || st_rc == 36) {
                /* 对端不认 Range（200 而不是 206）或给了错范围：续不了，退回整份重下 */
                logline("pull: 对端不支持续传（curl=%d），整份重下", st_rc);
                unlink(staged);
                have = 0; got = 0;
                snprintf(cmd, sizeof(cmd), "%s -fsSL --connect-timeout 20 -o '%s' '%s' 2>/tmp/.pull", curl, staged, url);
                rc = system(cmd);
                struct stat cs2;
                if (rc == 0 && stat(staged, &cs2) == 0) got = (long)cs2.st_size;
                logline("pull via curl(重下) rc=%d bytes=%ld", WEXITSTATUS(rc), got);
            } else {
                rc = st_rc;
            }
        } else {
            if (have > 0) {
                logline("pull: 无 Content-Length，无法判断续传边界，丢弃 %ld 字节重下", have);
                unlink(staged); have = 0; got = 0;
            }
            snprintf(cmd, sizeof(cmd), "%s -fsSL --connect-timeout 20 -o '%s' '%s' 2>/tmp/.pull", curl, staged, url);
            rc = system(cmd);
            int st_rc = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
            struct stat cs;
            if (st_rc == 0 && stat(staged, &cs) == 0) got = (long)cs.st_size;
            logline("pull via curl rc=%d bytes=%ld", st_rc, got);
            rc = st_rc;
        }
    } else {
        got = net_http_get(url, staged);
        rc = got > 0 ? 0 : -1;
        logline("pull via builtin rc=%d bytes=%ld", rc, got);
    }
    long dt = (long)ETICK() - t0;
    if (rc != 0) rc = -1;

    struct stat st;
    if (rc != 0 || stat(staged, &st) != 0 || st.st_size < 1024) {
        char fl[160] = "";
        FILE *pf = fopen("/tmp/.pull", "r");
        if (pf) { if (!fgets(fl, sizeof(fl), pf)) fl[0] = 0; fclose(pf); }
        fl[strcspn(fl, "\n")] = 0;
        long kept = (stat(staged, &st) == 0) ? (long)st.st_size : 0;
        if (kept >= 1024) {
            snprintf(line, sizeof(line), "AI> 下载中断（已保留 %.1f MB，重新 /pull 会从断点续传）：%s",
                     (double)kept / 1048576.0, fl[0] ? fl : "网络中断");
        } else {
            if (kept > 0) unlink(staged);
            snprintf(line, sizeof(line), "AI> 下载失败（%.1f s）：%s", dt / 1000.0,
                     fl[0] ? fl : "连不上或对端非 2xx");
        }
        ui_hist_add(s, line, C_WARN);
        logline("pull FAILED url=%s got=%ld kept=%ld why=%s", url, got, kept, fl[0] ? fl : "no-detail");
        return;
    }
    unsigned char magic[4] = {0};
    FILE *mf = fopen(staged, "rb");
    if (mf) { size_t r = fread(magic, 1, 4, mf); (void)r; fclose(mf); }
    if (memcmp(magic, "GGUF", 4) != 0) {
        char l2[260];
        snprintf(l2, sizeof(l2), "AI> 拒绝：文件头不是 GGUF（%02x %02x %02x %02x），已丢弃",
                 magic[0], magic[1], magic[2], magic[3]);
        ui_hist_add(s, l2, C_WARN);
        logline("pull BAD MAGIC rc=%d size=%ld", rc, (long)st.st_size);
        unlink(staged);
        return;
    }
    /* 续传最容易出的错是「curl 说成功但文件少了尾巴」（连接提前关闭）——
     * 有 Content-Length 就逐字节对，对不上不算成功，暂存留着下次继续。 */
    if (want > 0 && st.st_size != want) {
        snprintf(line, sizeof(line), "AI> 下载不完整：%ld / %ld 字节（已保留，重新 /pull 续传）",
                 (long)st.st_size, want);
        ui_hist_add(s, line, C_WARN);
        logline("pull INCOMPLETE size=%ld want=%ld keep", (long)st.st_size, want);
        return;
    }
    rename(staged, dst);
    unlink(uf); rmdir(fdir);   /* 成功后不留 URL 记录，目录空了就收掉 */
    snprintf(line, sizeof(line), "AI> 已下载 %s（%.1f MB，%.1f s）→ %s",
             base, (double)st.st_size / 1048576.0, dt / 1000.0, dst);
    ui_hist_add(s, line, C_TEXT);
    logline("pull OK url=%s → %s %ld bytes %.1fs", url, dst, (long)st.st_size, dt / 1000.0);
}

/* /model add：开源模型源与可下载清单。
 * 不把模型打进 ISO：先列 provider，再列该 provider 的 GGUF，编号下载走同一 /pull。
 * 这样安装时/安装完成后都能按同一入口选择，镜像默认体积不背上 1.1 GB。 */
static const model_provider_t *model_provider_find(const char *s)
{
    if (!s || !s[0]) return NULL;
    for (size_t i = 0; i < sizeof(g_model_providers) / sizeof(g_model_providers[0]); i++) {
        if (!strcasecmp(s, g_model_providers[i].id) || !strcasecmp(s, g_model_providers[i].name))
            return &g_model_providers[i];
        if (!strcmp(s, i == 0 ? "1" : "2")) return &g_model_providers[i];
    }
    return NULL;
}

static void cmd_model_add(ui_state_t *s, const char *arg)
{
    while (arg && *arg == ' ') arg++;
    if (!arg || !*arg) {
        ui_hist_add(s, "AI> 可选开源模型源（不预装模型，下载后 /model 切换）：", C_TEXT);
        for (size_t i = 0; i < sizeof(g_model_providers) / sizeof(g_model_providers[0]); i++) {
            char line[300];
            snprintf(line, sizeof(line), "AI> %zu) %s [%s] — %s（%d 个模型）",
                     i + 1, g_model_providers[i].name, g_model_providers[i].id,
                     g_model_providers[i].note, g_model_providers[i].n);
            ui_hist_add(s, line, C_TEXT);
        }
        ui_hist_add(s, "AI> 选择：/model add hf 或 /model add ms", C_TEXT);
        return;
    }

    char tok[80]; const char *rest;
    size_t tl = 0;
    while (arg[tl] && arg[tl] != ' ' && tl < sizeof(tok) - 1) { tok[tl] = arg[tl]; tl++; }
    tok[tl] = 0;
    rest = arg + tl;
    while (*rest == ' ') rest++;
    const model_provider_t *p = model_provider_find(tok);
    if (!p) {
        char line[220];
        snprintf(line, sizeof(line), "AI> 没有模型源 %s；/model add 查看可选源", tok);
        ui_hist_add(s, line, C_WARN);
        return;
    }
    if (!*rest) {
        char line[300];
        snprintf(line, sizeof(line), "AI> %s 可下载模型（共 %d 个，开源 GGUF）：", p->name, p->n);
        ui_hist_add(s, line, C_TEXT);
        for (int i = 0; i < p->n; i++) {
            snprintf(line, sizeof(line), "AI> %d) %s — %.0f MB", i + 1,
                     p->items[i].file, (double)p->items[i].bytes / 1048576.0);
            ui_hist_add(s, line, C_TEXT);
        }
        snprintf(line, sizeof(line), "AI> 下载：/model add %s <编号>", p->id);
        ui_hist_add(s, line, C_TEXT);
        return;
    }

    int idx = atoi(rest);
    if (idx < 1 || idx > p->n) {
        char line[160];
        snprintf(line, sizeof(line), "AI> 编号应在 1~%d（/model add %s 看清单）", p->n, p->id);
        ui_hist_add(s, line, C_WARN);
        return;
    }
    const model_offer_t *m = &p->items[idx - 1];
    char line[700], path[640];
    snprintf(line, sizeof(line), "AI> 开始从 %s 下载 %s（约 %.0f MB）…", p->name, m->file,
             (double)m->bytes / 1048576.0);
    ui_hist_add(s, line, C_TEXT);
    snprintf(path, sizeof(path), "/var/agent/models/%s", m->file);
    cmd_pull(s, m->url, "/var/agent/models");
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 1048576) {
        snprintf(line, sizeof(line), "AI> 下载完成：%s（%.0f MB）。输入 /model 选择，或 /model add %s 重新下载。",
                 m->file, (double)st.st_size / 1048576.0, p->id);
        ui_hist_add(s, line, C_TEXT);
        logline("model add OK source=%s file=%s bytes=%lld", p->id, path, (long long)st.st_size);
    } else {
        snprintf(line, sizeof(line), "AI> 下载未完成：%s 不存在或小于 1 MB；看上方 /pull 结果。", m->file);
        ui_hist_add(s, line, C_WARN);
        logline("model add FAILED source=%s url=%s", p->id, m->url);
    }
}

/* /model <n>：真停旧引擎、真装新模型，成功与否只看端口是否起来 + 日志时间。
 * 慢机器上换 7B 级模型可能要几分钟（TCG 更久），所以给状态栏和串口都留进度。 */
static void cmd_model_select(ui_state_t *s, fb_t *fb, text_t *tx, int have_font, const char *arg)
{
    static char (*paths)[420] = NULL;
    if (!paths) paths = malloc(64 * 420);
    int n = paths ? collect_models(paths, 64) : 0;
    if (!n) { ui_hist_add(s, "AI> 没有可切换的模型", C_WARN); return; }
    int idx = atoi(arg);
    if (idx < 1 || idx > n) {
        char line[120];
        snprintf(line, sizeof(line), "AI> 编号应在 1~%d（/model 看列表）", n);
        ui_hist_add(s, line, C_WARN);
        return;
    }
    const char *path = paths[idx - 1];
    char line[360];
    if (g_model_cur[0] && !strcmp(path, g_model_cur)) {
        ui_hist_add(s, "AI> 这个模型已经在用了", C_TEXT);
        return;
    }
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    snprintf(line, sizeof(line), "AI> 切换模型 → %s（%.0f MB）…", b, file_mb(path));
    ui_hist_add(s, line, C_TEXT);
    ui_set_status(s, "装载模型 %s", b);
    if (have_font) ui_render(fb, tx, s);
    logline("model switch 请求：%s（旧=%s）", path, g_model_cur[0] ? g_model_cur : "-");

    long t0 = (long)ETICK();
    engine_stop(&g_ep);
    long t_stop = (long)ETICK() - t0;
    const char *w = getenv("AGO_ENGINE_WAIT");
    long boot_wait = w ? atol(w) : 180000;
    int rc_thr = 1;
    {   /* 第八十五轮：这里原来写死 4，2 核机上就等于超订线程；跟开机路径一样按核数算 */
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        if (ncpu < 1) ncpu = 1; if (ncpu > 8) ncpu = 8;
        rc_thr = (int)ncpu;
    }
    int rc = engine_start(&g_ep, path, rc_thr, boot_wait);
    long dt = (long)ETICK() - t0;
    if (rc != 0) {
        snprintf(line, sizeof(line), "AI> 切换失败（status=%d，%.1f s），旧模型已停", g_eng_status, dt / 1000.0);
        ui_hist_add(s, line, C_WARN);
        logline("model switch FAILED rc=%d status=%d stop=%ldms total=%ldms",
                rc, g_eng_status, t_stop, dt);
        g_model_cur[0] = 0;
        ui_set_status(s, "就绪");
        return;
    }
    snprintf(g_model_cur, sizeof(g_model_cur), "%s", path);
    model_pref_save(path);
    snprintf(s->model, sizeof(s->model), "%s", b);
    snprintf(line, sizeof(line), "AI> 已切到 %s（停旧 %ld ms，装载 %.1f s）", b, t_stop, (dt - t_stop) / 1000.0);
    ui_hist_add(s, line, C_TEXT);
    logline("model switch OK → %s pid=%d stop=%ldms load=%ldms", path, (int)g_ep.pid, t_stop, dt - t_stop);
    ui_set_status(s, "就绪");
    if (have_font) ui_render(fb, tx, s);
}

/* 按 /proc/<pid>/cmdline 里的关键字找进程（找不到返回 -1）。
 * 与 engine.c 的 kill_stale_engine 同思路，但这里只查不杀。 */
static int find_proc_by_cmdline(const char *needle)
{
    DIR *dp = opendir("/proc");
    if (!dp) return -1;
    struct dirent *e; int hit = -1;
    while ((e = readdir(dp))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char path[64]; snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char cmd[512] = {0};
        size_t r = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f); (void)r;
        if (strstr(cmd, needle)) { hit = atoi(e->d_name); break; }
    }
    closedir(dp);
    return hit;
}

/* 时长：纯数字=秒；后缀 s/m/h/d 分别按秒/分/时/天（/timer 30s、/every 1h） */
static long parse_dur(const char *a)
{
    char *end = NULL;
    double v = strtod(a, &end);
    if (end == a || v <= 0) return -1;
    long mult = 1;
    if (*end == 's' || *end == 'S') mult = 1;
    else if (*end == 'm' || *end == 'M') mult = 60;
    else if (*end == 'h' || *end == 'H') mult = 3600;
    else if (*end == 'd' || *end == 'D') mult = 86400;
    return (long)(v * mult);
}

static void cmd_devices(ui_state_t *s)
{
    int n = 0;
    for (int i = 0; i < 32; i++) {
        char ev[64];
        snprintf(ev, sizeof(ev), "/dev/input/event%d", i);
        int fd = open(ev, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        char name[128] = "(无名)";
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        close(fd);
        char line[220];
        snprintf(line, sizeof(line), "AI> %s %s", ev, name);
        ui_hist_add(s, line, C_TEXT);
        n++;
    }
    if (!n) ui_hist_add(s, "AI> 没有 /dev/input/event*（键盘鼠标都没接上）", C_WARN);
}

static void submit_turn(ui_state_t *s, fb_t *fb, text_t *tx, int have_font);

/* ---- SSH 服务端：dropbear ------------------------------------------------
 * 镜像不再预置固定 authorized_keys；安装器把用户公钥写到目标盘 p1，
 * 首启由 sshd_prepare_keys() 复制到 /var/agent/ssh/authorized_keys
 * （/root/.ssh 是指向 /var/agent/ssh 的符号链接）。
 * 密码登录默认开启，root 默认密码 agentos；首次登录后应立刻改密。
 * 主机密钥在构建期生成并随 payload 走（squashfs 只读，运行时无法 dropbear -R 生成）。
 * 日志写 /var/agent/sshd.log（p3 ext4 可写，重启还在，方便事后取证）。
 * 不阻塞 UI：fork + setsid，PID1 继续跑自己的循环。 */
static char *read_key_text(const char *path);

static pid_t sshd_launch(const char *db, const char *hk)
{
    pid_t p = fork();
    if (p == 0) {
        setsid();
        int f = open("/var/agent/sshd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (f >= 0) { dup2(f, 1); dup2(f, 2); close(f); }
        setenv("HOME", "/root", 1);
        /* -F 前台（好让父进程判断它是否真起来了）/ -p 22 / -r 显式主机密钥。
         * 不再传 -s：镜像已带 /etc/shadow，密码认证是交付能力的一部分。
         * 别再传 -E：这个 dropbear 是带 syslog 编的，-E 属非法选项，
         * 直接 "Invalid option -E" + usage 退出，端口上表现为 Connection reset（E146）。 */
        execl(db, "dropbear", "-F", "-p", "22", "-r", hk, (char *)NULL);
        _exit(127);
    }
    return p;
}

/* 读一小段文本并去掉行尾空白；读不到/为空返回 NULL。用于比较 p1 公钥与
 * /var/agent/ssh/authorized_keys，避免旧的“已有就不覆盖”让重装后的新公钥失效。 */
static char *read_text_file_quiet(const char *path)
{
    int f = open(path, O_RDONLY);
    if (f < 0) return NULL;
    char *b = malloc(8700);
    if (!b) { close(f); return NULL; }
    ssize_t n = read(f, b, 8192);
    close(f);
    if (n <= 0) { free(b); return NULL; }
    b[n] = 0;
    while (n && (b[n-1] == '\n' || b[n-1] == '\r' || b[n-1] == ' ' || b[n-1] == '\t')) b[--n] = 0;
    if (!b[0]) { free(b); return NULL; }
    return b;
}

/* 从 p1 的 /agentos-ssh/authorized_keys 取安装期注入的公钥。
 * p1 是 FAT32 ESP，标签在 x86/arm64 两条构建链上分别是 AGENTOS / AGENTOSESP。
 * 每次首启都对比 p1 与现有 key：新 key 覆盖旧 key；p1 明确没有 key 时撤掉旧 key，
 * 不能因为“已有 authorized_keys”就跳过，否则重装换钥后旧私钥仍能登录。 */
static void sshd_prepare_keys(void)
{
    const char *dst = "/var/agent/ssh/authorized_keys";
    if (mkdir("/var/agent/ssh", 0700) != 0 && errno != EEXIST)
        logline("sshd: mkdir /var/agent/ssh 失败 errno=%d", errno);
    chmod("/var/agent/ssh", 0700);

    char root[128] = "", p1[160] = "";
    if (find_root_dev(root, sizeof(root)) == 0) {
        size_t l = strlen(root);
        if (l > 0 && root[l-1] >= '0' && root[l-1] <= '9') {
            if (strstr(root, "nvme") || strstr(root, "mmcblk"))
                snprintf(p1, sizeof(p1), "%.*sp1", (int)(l - 1), root);
            else
                snprintf(p1, sizeof(p1), "%.*s1", (int)(l - 1), root);
        }
    }
    const char *labels[] = {
        "/dev/disk/by-label/AGENTOS",
        "/dev/disk/by-label/AGENTOSESP",
        "/dev/disk/by-label/AGENTOSEFI",
        NULL
    };
    const char *mnt = "/tmp/agentos-esp";
    mkdir(mnt, 0755);
    int mounted = 0;
    if (p1[0] && mount(p1, mnt, "vfat", MS_RDONLY, "iocharset=utf8") == 0) mounted = 1;
    for (int i = 0; !mounted && labels[i]; i++) {
        if (access(labels[i], F_OK) == 0 && mount(labels[i], mnt, "vfat", MS_RDONLY, "iocharset=utf8") == 0)
            mounted = 1;
    }
    if (!mounted) {
        logline("sshd: 没有找到 p1 引导分区，安装期公钥注入跳过（密码登录仍可用）");
        return;
    }
    char src[256];
    snprintf(src, sizeof(src), "%s/agentos-ssh/authorized_keys", mnt);
    if (access(src, R_OK) != 0) {
        /* 安装器明确没注入公钥时，要撤掉上一次安装留下的旧 key；
         * 否则“跳过”重装后旧私钥仍然能登录，和“仅密码登录”的承诺不符。 */
        if (unlink(dst) == 0)
            logline("sshd: p1 里没有 /agentos-ssh/authorized_keys，已移除旧 authorized_keys（仅密码登录）");
        else
            logline("sshd: p1 里没有 /agentos-ssh/authorized_keys（仅密码登录）");
    } else {
        char *k = read_key_text(src);
        if (k) {
            char *old = read_text_file_quiet(dst);
            size_t n = strlen(k);
            if (old && strcmp(old, k) == 0) {
                logline("sshd: p1 公钥与现有 /root/.ssh/authorized_keys 相同（%zu B），不重复写", n);
                free(old);
            } else {
                int f = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (f >= 0) {
                    if (write(f, k, n) == (ssize_t)n && (n == 0 || k[n-1] == '\n' || write(f, "\n", 1) == 1)) {
                        fsync(f);
                        if (old) logline("sshd: 已从 p1 更新 /root/.ssh/authorized_keys（%zu B，替换旧 %zu B）", n, strlen(old));
                        else    logline("sshd: 已从 p1 注入 /root/.ssh/authorized_keys（%zu B）", n);
                    } else logline("sshd: 写 /root/.ssh/authorized_keys 失败 errno=%d", errno);
                    close(f);
                } else logline("sshd: 打不开 /root/.ssh/authorized_keys errno=%d", errno);
                free(old);
            }
            free(k);
        }
    }
    umount2(mnt, MNT_DETACH);
}

/* SFTP 路径自愈：dropbear 编译期固定 /usr/libexec/sftp-server。
 * 已安装的旧 p2 可能只有 /opt/agentos/bin/sftp-server 而没有这根软链，
 * 或升级后 /usr/libexec 被替换；启动 SSH 前补链，避免出现
 * “sh: /usr/libexec/sftp-server: not found”。二进制本身缺失时明确记日志。 */
static void sshd_ensure_sftp(void)
{
    const char *path = "/usr/libexec/sftp-server";
    const char *src = "/opt/agentos/bin/sftp-server";
    if (access(path, X_OK) == 0) return;
    if (access(src, X_OK) != 0) {
        logline("sshd: 缺 %s（SFTP 不可用；本机没有 sftp-server 二进制）", src);
        return;
    }
    mkdir("/usr/libexec", 0755);
    unlink(path);
    if (symlink(src, path) == 0)
        logline("sshd: 已补 %s -> %s", path, src);
    else
        logline("sshd: 补 %s 失败 errno=%d", path, errno);

#if defined(__x86_64__)
    const char *libdir = "/lib/x86_64-linux-gnu";
#elif defined(__aarch64__)
    const char *libdir = "/lib/aarch64-linux-gnu";
#else
    const char *libdir = NULL;
#endif
    if (libdir && access("/opt/agentos/bin/libc.so.6", R_OK) == 0) {
        char lp[160];
        snprintf(lp, sizeof(lp), "%s/libc.so.6", libdir);
        if (access(lp, F_OK) != 0) {
            mkdir(libdir, 0755);
            unlink(lp);
            if (symlink("/opt/agentos/bin/libc.so.6", lp) == 0)
                logline("sshd: 已补 %s -> /opt/agentos/bin/libc.so.6", lp);
        }
    }
}

static void sshd_spawn(void)
{
    const char *db = "/opt/agentos/bin/dropbear";
    const char *hk = "/opt/agentos/share/ssh/dropbear_ed25519_host_key";
    const char *ak = "/root/.ssh/authorized_keys";
    if (getenv("AGO_NO_SSHD")) { logline("sshd: AGO_NO_SSHD 已设，跳过"); return; }
    if (access(db, X_OK) != 0) { logline("sshd: 缺 %s，远端登录不可用", db); return; }
    sshd_ensure_sftp();
    if (access(hk, R_OK) != 0)  logline("sshd: 宿主密钥读不到（%s），启动会失败", hk);
    mkdir("/var/agent", 0755);
    sshd_prepare_keys();
    if (access(ak, R_OK) != 0) logline("sshd: 没有 %s；仅密码登录（root/agentos）", ak);
    pid_t p = sshd_launch(db, hk);
    if (p <= 0) { logline("sshd: fork 失败"); return; }
    usleep(300 * 1000);
    int st = 0;
    if (waitpid(p, &st, WNOHANG) == p) {
        logline("sshd: dropbear 启动后退出 status=%d（看 /var/agent/sshd.log）", st);
        return;
    }
    logline("sshd: dropbear pid=%d 监听 0.0.0.0:22（密码+公钥）", (int)p);
}

/* cbmcpd：CustomBrowser 的 MCP HTTP 网关，PID1 启动链里常驻。
 * 它只监听 127.0.0.1:9333，真正的浏览器子进程由它按需拉起；
 * /mcp 的默认行在 mcp.c 首启时写入，不在这里碰用户配置。
 * 日志落 /var/agent/cbmcpd.log（p3 可写、重启还在）。 */
static pid_t cbmcpd_launch(void)
{
    pid_t p = fork();
    if (p == 0) {
        setsid();
        int f = open("/var/agent/cbmcpd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (f >= 0) { dup2(f, 1); dup2(f, 2); close(f); }
        mkdir("/var/agent/cbhome", 0755);
        setenv("HOME", "/var/agent/cbhome", 1);
        setenv("CUSTOMBROWSER_DATA_DIR", "/var/agent/cbhome/.local/share/CustomBrowser", 1);
        setenv("CUSTOMBROWSER_MCP_ENDPOINT",
               "/var/agent/cbhome/.local/share/CustomBrowser/custombrowser.sock", 1);
        {
            const char *old = getenv("LD_LIBRARY_PATH");
            char lp[1024];
            snprintf(lp, sizeof(lp), "/opt/agentos/lib/custombrowser:/opt/agentos/custombrowser/lib%s%s",
                     old && *old ? ":" : "", old && *old ? old : "");
            setenv("LD_LIBRARY_PATH", lp, 1);
        }
        execl("/opt/agentos/bin/cbmcpd", "cbmcpd", (char *)NULL);
        _exit(127);
    }
    return p;
}

static void cbmcpd_spawn(void)
{
    const char *bin = "/opt/agentos/bin/cbmcpd";
    if (getenv("AGO_NO_CBMCPD")) { logline("cbmcpd: AGO_NO_CBMCPD 已设，跳过"); return; }
    if (access(bin, X_OK) != 0) { logline("cbmcpd: 缺 %s，/mcp 默认服务端不可用", bin); return; }
    mkdir("/var/agent", 0755);
    pid_t p = cbmcpd_launch();
    if (p <= 0) { logline("cbmcpd: fork 失败 errno=%d", errno); return; }
    usleep(250 * 1000);
    int st = 0;
    if (waitpid(p, &st, WNOHANG) == p) {
        logline("cbmcpd: 启动后退出 status=%d（看 /var/agent/cbmcpd.log）", st);
        return;
    }
    logline("cbmcpd: pid=%d 监听 127.0.0.1:9333/mcp（日志 /var/agent/cbmcpd.log）", (int)p);
}

/* CustomBrowser 后端：cbmcpd 只是 HTTP→stdio 网关，workspace_* / browser_* 真正
 * 要连的是 custombrowser 的控制 socket。E313 只在文档里写明“不自动启动”，
 * 结果镜像首启后 /mcp 能 initialize，但一调 workspace_* 就 isError:true。
 * 这里在 PID1 里启动 cb serve；它自己是 setsid 的，启动完成就退出，Xvfb 与
 * custombrowser 留在后台。数据目录必须落 /var/agent/cbhome，不能落只读 /root。
 * AGO_NO_CB_SERVE=1 给内存/无浏览器取证场景留关闭开关。 */
static void cb_serve_spawn(void)
{
    if (getenv("AGO_NO_CB_SERVE")) { logline("cbserve: AGO_NO_CB_SERVE 已设，跳过"); return; }
    const char *cb = "/opt/agentos/custombrowser/bin/cb";
    if (access(cb, X_OK) != 0) {
        logline("cbserve: 没有 %s，跳过浏览器后端", cb);
        return;
    }
    if (access("/opt/agentos/custombrowser/bin/custombrowser", X_OK) != 0) {
        logline("cbserve: 没有 custombrowser，跳过浏览器后端");
        return;
    }
    if (access("/opt/agentos/bin/Xvfb", X_OK) != 0 && access("/usr/bin/Xvfb", X_OK) != 0) {
        logline("cbserve: 没有 Xvfb，跳过浏览器后端（cb serve 会报错）");
        return;
    }
    mkdir("/var/agent", 0755);
    mkdir("/var/agent/cbhome", 0755);
    pid_t p = fork();
    if (p == 0) {
        setsid();
        int f = open("/var/agent/cbserve.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (f >= 0) { dup2(f, 1); dup2(f, 2); close(f); }
        setenv("HOME", "/var/agent/cbhome", 1);
        setenv("CUSTOMBROWSER_DATA_DIR", "/var/agent/cbhome/.local/share/CustomBrowser", 1);
        setenv("CUSTOMBROWSER_DISPLAY", ":99", 1);
        if (access("/opt/agentos/bin/agent-cefclient", X_OK) == 0)
            setenv("CUSTOMBROWSER_CEFCLIENT", "/opt/agentos/bin/agent-cefclient", 1);
        execl(cb, "cb", "serve", (char *)NULL);
        _exit(127);
    }
    if (p <= 0) { logline("cbserve: fork 失败 errno=%d", errno); return; }
    usleep(300 * 1000);
    int st = 0;
    if (waitpid(p, &st, WNOHANG) == p) {
        logline("cbserve: cb serve 启动后退出 status=%d（看 /var/agent/cbserve.log）", st);
        return;
    }
    logline("cbserve: pid=%d 启动中（socket /var/agent/cbhome/.local/share/CustomBrowser/custombrowser.sock，日志 /var/agent/cbserve.log）", (int)p);
}

/* 定时任务到点就真的跑一轮：当成一条用户输入走同一条 dispatch，
 * 这样 /timer /every 触发的东西和用户敲进去的完全一样，不存在两套语义。 */
static int sched_tick(ui_state_t *s, fb_t *fb, text_t *tx, int have_font)
{
    char prompt[400]; long secs = 0;
    int fired = 0;
    while (sched_due(time(NULL), prompt, sizeof(prompt), &secs)) {
        char hh[460];
        snprintf(hh, sizeof(hh), "你> %s", prompt);
        ui_hist_add(s, hh, C_ACCENT);
        logline("sched: 触发任务（%lds）%s", secs, prompt);
        snprintf(s->input, sizeof(s->input), "%s", prompt);
        submit_turn(s, fb, tx, have_font);
        if (have_font) ui_render(fb, tx, s);
        fired++;
        if (fired > 4) break;          /* 补跑上限，别把界面卡死 */
    }
    return fired;
}

/* 第六十六轮：答复按句子切块进历史区（原来内联在 submit_turn，现在同步/异步两条路共用） */
static void render_answer(ui_state_t *s, const char *A)
{
    if (!A || !A[0]) { ui_hist_add(s, "AI> (引擎无输出)", C_WARN); return; }
    char chunk[220]; size_t cl = 0; int first = 1;
    for (const char *p = A; *p; p++) {
        size_t need = 1;
        if ((unsigned char)*p >= 0xE0) need = 3;
        else if ((unsigned char)*p >= 0xC0) need = 2;
        if (cl + need + 8 >= sizeof(chunk) || *p == '\n') {
            chunk[cl] = 0;
            char line[240];
            snprintf(line, sizeof(line), "%s%s", first ? "AI> " : "    ", chunk);
            if (chunk[0]) ui_hist_add(s, line, C_TEXT);
            first = 0; cl = 0;
            if (*p == '\n') continue;
        }
        memcpy(chunk + cl, p, need); cl += need; p += need - 1;
    }
    chunk[cl] = 0;
    if (cl) {
        char line[240];
        snprintf(line, sizeof(line), "%s%s", first ? "AI> " : "    ", chunk);
        ui_hist_add(s, line, C_TEXT);
    }
}

/* 第三方 API 的推理增量也要进历史：GUI 和 SSH TUI 共用 ui_state_t，
 * 这里按 ui_hist_add 落行，SSH 的 tui_server_poll 看到 hist.n 变化会自动重绘。
 * 只做展示，不把推理文本交给 main_tool_run，避免思考里的 RUN: 被误执行。 */
static void render_reasoning(ui_state_t *s, const char *R)
{
    if (!R || !*R) return;
    char chunk[220]; size_t cl = 0; int first = 1;
    size_t total = 0;
    const char *p = R;
    for (; *p && total < 6000; p++) {
        size_t need = 1;
        if ((unsigned char)*p >= 0xE0) need = 3;
        else if ((unsigned char)*p >= 0xC0) need = 2;
        if (cl + need + 8 >= sizeof(chunk) || *p == '\n') {
            chunk[cl] = 0;
            if (chunk[0]) {
                char line[240];
                snprintf(line, sizeof(line), "%s%s", first ? "思考> " : "      ", chunk);
                ui_hist_add(s, line, C_DIM);
                first = 0;
            }
            cl = 0;
            if (*p == '\n') { total++; continue; }
        }
        memcpy(chunk + cl, p, need); cl += need; p += need - 1;
        total++;
    }
    chunk[cl] = 0;
    if (cl) {
        char line[240];
        snprintf(line, sizeof(line), "%s%s", first ? "思考> " : "      ", chunk);
        ui_hist_add(s, line, C_DIM);
    }
    if (*p) ui_hist_add(s, "思考> …（推理过长，已截断）", C_DIM);
}

/* ---------- 第九十六轮：主对话自动工具循环 ----------
 * 第九十五轮只把技能清单做出来了，主对话仍然“问一句、答一句”：模型即使写了
 * RUN: 也没人执行。这里把 /task 子 agent 已经验证过的“RUN → 执行 → 再问”搬到
 * 前台，并让内置斜杠命令走同一条执行器，而不是只把命令名写进提示词。
 */
#define MAIN_TOOL_ROUNDS 4
#define MAIN_TOOL_CTX    1200
#define MAIN_TOOL_OUT    600
#define MAIN_TOOL_PROMPT 2400
/* 工具结果摘要给终答模型看，必须保留“第一行之后才是正文”的常见输出形态：
 * df -h 第一行是表头、第二行才是根分区使用率；ls 多行目录更是如此。
 * 仍设每工具 10 行/360 字节和总 1200 字节上限，避免 1.5B/TCG 的终答 prefill
 * 回到 290 token 以上、把一次回复拖过 600 s。 */
#define MAIN_TOOL_DIGEST_LINES 10
#define MAIN_TOOL_DIGEST_BYTES 360

typedef struct {
    int  active;
    char base[256];
    char ctx[MAIN_TOOL_CTX];
    char digest[MAIN_TOOL_CTX];
    int  round;
    int  tools;
    int  ndone;
    int  force_final;
    char done[MAIN_TOOL_ROUNDS * 3][300];
    char model[320];
    int  threads;
    long ask_ms;
    char sys[900];
    char final_text[512];   /* 系统信息三件套已执行时，由工具结果直接拼出的确定性终答 */
    int  fact_skills;       /* /skill list 的“共 N 个”已解析 */
    int  fact_root;         /* ls -l / 的首条目已解析 */
} main_tool_t;

static main_tool_t g_mt;

static int agent_internal_exec(ui_state_t *s, const char *cmd, char *out, size_t cap);
static int agent_exec_one(ui_state_t *s, const char *cmd, char *out, size_t cap,
                          long timeout_ms, long *ms, int *truncated, int *internal);

/* 与 tasks.c 同一判定：/skill 是内置命令，/usr/bin/ls 是绝对路径外部命令。
 * 只看首字符会把绝对路径全部误送进内置分发。 */
static int agent_is_internal_cmd(const char *cmd)
{
    if (!cmd) return 0;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    if (*cmd != '/') return 0;
    for (cmd++; *cmd && *cmd != ' ' && *cmd != '\t' && *cmd != '\n'; cmd++)
        if (*cmd == '/') return 0;
    return 1;
}

static void main_tool_begin(const char *q, const char *model, int threads, long ask_ms)
{
    memset(&g_mt, 0, sizeof(g_mt));
    g_mt.active = 1;
    snprintf(g_mt.base, sizeof(g_mt.base), "%s", q ? q : "");
    snprintf(g_mt.model, sizeof(g_mt.model), "%s", model ? model : "");
    g_mt.threads = threads;
    g_mt.ask_ms = ask_ms;
    /* 1.5B 在 TCG 上实测：把完整技能目录塞进每轮提示会让首轮 prompt eval
     * 超过 300 s，连一个 token 都出不来。工具提示只保留可执行规则；命令名
     * 不确定时让模型自己先 RUN: /skill list，目录仍然可查，不再每轮重复。 */
    snprintf(g_mt.sys, sizeof(g_mt.sys),
             "你可以先执行任意技能或命令，再基于真实输出回答。"
             "需要事实或系统信息时只输出一行 RUN: <命令>，一次一条，不要编号或解释；"
             "结果回来再决定下一条。内置/应用/自身命令（如 /agent status）都可 RUN；"
             "技能入口不确定时先 RUN: /skill list，读说明用 RUN: /skill show <名字>，"
             "再按说明逐步执行。禁止伪造命令输出。");
    logline("main tool begin q=%.80s sys_len=%zu ctx_cap=%d out_cap=%d",
            g_mt.base, strlen(g_mt.sys), (int)MAIN_TOOL_CTX, (int)MAIN_TOOL_OUT);
#ifdef AGO_DEBUG_MAIN_TOOL
    logline("main tool sys=%.200s", g_mt.sys);
#endif
}

static int main_tool_has_sysinfo(void)
{
    int hv = 0, hm = 0, hu = 0;
    for (int i = 0; i < g_mt.ndone; i++) {
        if (!strcmp(g_mt.done[i], "/version")) hv = 1;
        else if (!strcmp(g_mt.done[i], "/model")) hm = 1;
        else if (!strcmp(g_mt.done[i], "uname -r")) hu = 1;
    }
    return hv && hm && hu;
}

static void main_tool_digest_cat(const char *s, size_t n)
{
    size_t used = strlen(g_mt.digest);
    size_t cap = sizeof(g_mt.digest);
    if (used + 1 >= cap || !s || !n) return;
    if (n > cap - 1 - used) n = cap - 1 - used;
    memcpy(g_mt.digest + used, s, n);
    g_mt.digest[used + n] = 0;
}

/* UTF-8 边界工具：工具输出可能是中文，也可能来自任意二进制的 --help。
 * 旧代码按字节截断会把一个汉字切成半截；这段半截字节再进 JSON 请求，
 * llama-server 直接回 400 Bad Request。截断和发送前都必须按码点收口。 */
static size_t utf8_char_len(const unsigned char *p, size_t avail)
{
    if (avail < 1) return 0;
    unsigned char c = p[0];
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) {
        if (avail >= 2 && (p[1] & 0xC0) == 0x80) return 2;
        return 0;
    }
    if (c >= 0xE0 && c <= 0xEF) {
        if (avail < 3 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return 0;
        if (c == 0xE0 && p[1] < 0xA0) return 0;          /* overlong */
        if (c == 0xED && p[1] >= 0xA0) return 0;         /* surrogate */
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (avail < 4 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 ||
            (p[3] & 0xC0) != 0x80) return 0;
        if (c == 0xF0 && p[1] < 0x90) return 0;          /* overlong */
        if (c == 0xF4 && p[1] >= 0x90) return 0;         /* > U+10FFFF */
        return 4;
    }
    return 0;
}

static size_t utf8_prefix_len(const char *s, size_t n)
{
    size_t i = 0, last = 0;
    while (i < n && s[i]) {
        size_t l = utf8_char_len((const unsigned char *)s + i, n - i);
        if (!l || i + l > n) break;
        i += l;
        last = i;
    }
    return last;
}

/* 把非法字节替换成 '?'，而不是让整个请求 400。只用于工具输出/上下文。 */
static void utf8_sanitize(char *s)
{
    if (!s) return;
    unsigned char *p = (unsigned char *)s, *w = p;
    size_t end = strlen(s);
    size_t i = 0, bad = 0;
    while (i < end) {
        size_t l = utf8_char_len(p + i, end - i);
        if (l) {
            if (w != p + i) memmove(w, p + i, l);
            w += l;
            i += l;
        } else {
            *w++ = '?';
            i++;
            bad++;
        }
    }
    *w = 0;
    if (bad) logline("utf8: 修复 %zu 个非法字节", bad);
}

/* 完整对话记忆（跨轮、跨重启由调用方持久化）：
 * 只记用户原话和最终回答，不把工具中间结果/推理链当成用户对话灌回去。 */
static void chat_ctx_save(void);

/* 8 MiB 是 provider 上下文的安全上限，不是“超过就静默丢掉”的理由。
 * 溢出时先把最早一段的用户问题压成一条长期记忆（下一次 chat_ctx_build 会注入），
 * 再从内存历史里移除这段；这样丢的是可回忆的摘要，而不是一整段用户事实。
 * 返回实际移除的字节数。 */
static size_t chat_ctx_compact(size_t need)
{
    size_t used = strlen(g_chat_ctx);
    size_t dropped = 0;
    while (used + need >= sizeof(g_chat_ctx) && used > 0) {
        size_t drop = used / 2;
        if (drop < 1) break;
        char *nl = strchr(g_chat_ctx + drop, '\n');
        if (nl) drop = (size_t)(nl - g_chat_ctx) + 1;
        else drop = used;                 /* 没有换行边界时最多整段摘要，别切坏 UTF-8 */

        char sum[560];
        size_t su = 0;
        int users = 0;
        const char *end = g_chat_ctx + drop;
        const char *p = g_chat_ctx;
        su += snprintf(sum, sizeof(sum), "[上下文压缩] 移除最早 %zu 字节", drop);
        while (p < end && su + 80 < sizeof(sum)) {
            const char *q = memchr(p, '\n', (size_t)(end - p));
            size_t len = q ? (size_t)(q - p) : (size_t)(end - p);
            if (len > 9 && !memcmp(p, "用户：", 9)) {
                size_t take = len - 9;
                if (take > 48) take = 48;
                users++;
                su += snprintf(sum + su, sizeof(sum) - su, "；用户：%.*s", (int)take, p + 9);
            }
            if (!q) break;
            p = q + 1;
        }
        if (!users) snprintf(sum, sizeof(sum), "[上下文压缩] 移除最早 %zu 字节（无用户提问）", drop);
        utf8_sanitize(sum);
        mem_add(sum);                      /* 摘要进长期记忆，下一轮请求会带上 */
        memmove(g_chat_ctx, g_chat_ctx + drop, used - drop + 1);
        used -= drop;
        dropped += drop;
        logline("ctx: 历史超限，压缩最早 %zu 字节 → 记忆，剩余 %zu 字节", drop, used);
    }
    return dropped;
}

static void chat_ctx_add(const char *q, const char *a)
{
    if (!q || !*q || !a || !*a) return;
    size_t used = strlen(g_chat_ctx);
    size_t add = strlen(q) + strlen(a) + 16;
    chat_ctx_compact(add);
    used = strlen(g_chat_ctx);
    if (used + add >= sizeof(g_chat_ctx)) {
        logline("ctx: 单轮内容超过 %u 字节，尾部截断", (unsigned)sizeof(g_chat_ctx));
        add = sizeof(g_chat_ctx) - used - 1;   /* snprintf 保证不越界，日志留证 */
    }
    snprintf(g_chat_ctx + used, sizeof(g_chat_ctx) - used,
             "用户：%s\n助手：%s\n", q, a);
    chat_ctx_save();
    logline("ctx: 追加一轮，历史 %zu 字节", strlen(g_chat_ctx));
}

static void chat_ctx_build(const char *q)
{
    char mem[4096] = "";
    mem_context(q, mem, sizeof(mem));
    snprintf(g_req_ctx, sizeof(g_req_ctx), "%s【历史对话】\n%s", mem, g_chat_ctx);
    utf8_sanitize(g_req_ctx);
    logline("ctx: 本轮请求上下文 %zu 字节（长期记忆 %zu，历史 %zu）",
            strlen(g_req_ctx), strlen(mem), strlen(g_chat_ctx));
}

static const char *chat_ctx_path(void)
{
    static char p[320];
    const char *e = getenv("AGO_STATE");
    const char *d = (e && *e) ? e : (access("/var/agent", W_OK) == 0 ? "/var/agent" : "/tmp/agent");
    snprintf(p, sizeof(p), "%s/chat_ctx.log", d);
    return p;
}

static void chat_ctx_save(void)
{
    FILE *f = fopen(chat_ctx_path(), "w");
    if (!f) return;
    size_t n = strlen(g_chat_ctx);
    fwrite(g_chat_ctx, 1, n, f);
    fflush(f);
    fsync(fileno(f));                 /* 断电/崩溃后仍要能载入，不靠下一次关机刷盘 */
    fclose(f);
    logline("ctx: 历史落盘 %zu 字节", n);
}

static void chat_ctx_load(void)
{
    FILE *f = fopen(chat_ctx_path(), "r");
    if (!f) return;
    size_t n = fread(g_chat_ctx, 1, sizeof(g_chat_ctx) - 1, f);
    fclose(f);
    g_chat_ctx[n] = 0;
    utf8_sanitize(g_chat_ctx);
    logline("ctx: 载入历史对话 %zu 字节（跨重启）", strlen(g_chat_ctx));
}


/* 把一个工具输出压成有上限的多行摘要。第一行保留在 "[cmd] " 同一行，
 * 方便 main_tool_make_sysinfo_answer 继续按原格式解析 /version、/model、
 * uname -r；后续行缩进两格，既保留 df/ls 的正文，也不和下一个工具的
 * "[cmd]" 头混在一起。 */
static void main_tool_digest_add(const char *cmd, const char *out)
{
    char head[180];
    snprintf(head, sizeof(head), "[%.120s] ", cmd ? cmd : "");
    main_tool_digest_cat(head, strlen(head));

    const char *p = out;
    while (p && (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t')) p++;
    if (!p || !*p) {
        main_tool_digest_cat("（无输出）\n\n", strlen("（无输出）\n\n"));
        return;
    }
    if (!strncmp(p, "AI> ", 4)) p += 4;

    int lines = 0, more = 0;
    size_t bytes = 0;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        size_t n = (size_t)(e - p);
        if (n) {
            if (lines >= MAIN_TOOL_DIGEST_LINES || bytes >= MAIN_TOOL_DIGEST_BYTES) {
                more = 1;
                break;
            }
            size_t remain = MAIN_TOOL_DIGEST_BYTES - bytes;
            if (n > remain) { n = remain; more = 1; }
            n = utf8_prefix_len(p, n);
            if (!n) { more = 1; break; }
            if (lines > 0) main_tool_digest_cat("  ", 2);
            main_tool_digest_cat(p, n);
            main_tool_digest_cat("\n", 1);
            bytes += n;
            lines++;
        }
        if (*e == '\r') e++;
        if (*e == '\n') e++;
        p = e;
        while (*p == '\n' || *p == '\r') p++;
    }
    if (more) main_tool_digest_cat("  …（摘要截断）\n", strlen("  …（摘要截断）\n"));
    main_tool_digest_cat("\n", 1);
}


/* 系统信息三项是确定值：/version、/model、uname -r 的第一行已经够拼出
 * “版本/模型文件名/内核”。1.5B 在异步路径的第二次终答实测只回了
 * “6.1.0-50-amd64”（14 字符），把前两项丢了；不能把产品正确性押在
 * 每次采样都听话上。这里直接用工具结果拼一行，模型不必再跑一遍。 */
static void main_tool_make_sysinfo_answer(void)
{
    const char *p, *e;
    char ver[160] = "", mdl[256] = "", kern[128] = "";

    p = strstr(g_mt.digest, "[/version] ");
    if (p) {
        p += strlen("[/version] ");
        if (!strncmp(p, "AgentOS ", 8)) p += 8;
        e = p;
        while (*e && *e != ' ' && *e != '\n' && *e != '\r' && (size_t)(e - p) < sizeof(ver) - 1) e++;
        memcpy(ver, p, (size_t)(e - p));
    }

    p = strstr(g_mt.digest, "[/model] ");
    if (p) {
        p += strlen("[/model] ");
        const char *g = strstr(p, ".gguf");
        if (g) {
            const char *b = g + 5;
            while (b > p && b[-1] != ' ' && b[-1] != ')' && b[-1] != '/') b--;
            size_t n = (size_t)(g + 5 - b);
            if (n >= sizeof(mdl)) n = sizeof(mdl) - 1;
            memcpy(mdl, b, n);
        }
    }

    p = strstr(g_mt.digest, "[uname -r] ");
    if (p) {
        p += strlen("[uname -r] ");
        e = p;
        while (*e && *e != ' ' && *e != '\n' && *e != '\r' && (size_t)(e - p) < sizeof(kern) - 1) e++;
        memcpy(kern, p, (size_t)(e - p));
    }

    if (ver[0] && mdl[0] && kern[0])
        snprintf(g_mt.final_text, sizeof(g_mt.final_text),
                 "AgentOS 版本：%s；当前模型文件名：%s；内核版本：%s。", ver, mdl, kern);
}


/* free -m 的两行输出同样是固定列语义：header 的 total…available，Mem: 行
 * 的 6 个值。1.5B 实测在第二轮会把已执行的 free -m 原样再要一遍（r108b：
 * 843 s 才结束，且答案还额外塞了 CPU），对这种系统事实直接解析收口。 */
static void main_tool_make_free_answer(const char *out)
{
    char buf[MAIN_TOOL_OUT];
    snprintf(buf, sizeof(buf), "%s", out ? out : "");
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        char *sp = NULL;
        char *tok[12];
        int nt = 0;
        char *t = strtok_r(line, " \t\r", &sp);
        while (t && nt < (int)(sizeof(tok) / sizeof(tok[0]))) {
            tok[nt++] = t;
            t = strtok_r(NULL, " \t\r", &sp);
        }
        /* free -m: "Mem:" + total used free shared buff/cache available */
        if (nt >= 7 && !strcmp(tok[0], "Mem:")) {
            const char *total = tok[1];
            const char *avail = tok[nt - 1];
            snprintf(g_mt.final_text, sizeof(g_mt.final_text),
                     "总内存 %s MB，可用 %s MB。", total, avail);
            logline("main tool free -> deterministic answer total=%s avail=%s",
                    total, avail);
            return;
        }
        line = strtok_r(NULL, "\n", &save);
    }
}

/* ip addr 的稳定事实是 inet 行里的非回环 IPv4。1.5B 在 r109a 里先正确
 * `RUN: ip addr`，又凭自己想象写出 `ip addr show 1:1 inet 192.168.1.1/24…`
 * 等三条伪命令；不把第一条有效结果收口，就会把伪命令也执行并拖到 700 s 仍无终答。 */
static int main_tool_wants_ip(void)
{
    return strcasestr(g_mt.base, "ipv4") || strcasestr(g_mt.base, "ip address") ||
           strcasestr(g_mt.base, "my ip") || strcasestr(g_mt.base, "ip addr");
}

static void main_tool_make_ip_answer(const char *out)
{
    char buf[MAIN_TOOL_OUT];
    snprintf(buf, sizeof(buf), "%s", out ? out : "");
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        const char *p = strstr(line, "inet ");
        if (p) {
            p += 5;
            char addr[80];
            size_t n = 0;
            while (p[n] && p[n] != ' ' && p[n] != '\r' && n + 1 < sizeof(addr)) {
                addr[n] = p[n];
                n++;
            }
            addr[n] = 0;
            /* 跳过 127.0.0.1/8；只接受带点和斜杠的 IPv4 CIDR。 */
            if (strncmp(addr, "127.", 4) && strchr(addr, '.') && strchr(addr, '/')) {
                snprintf(g_mt.final_text, sizeof(g_mt.final_text),
                         "非回环 IPv4 地址：%s。", addr);
                logline("main tool ip -> deterministic answer addr=%s", addr);
                return;
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
}

/* /agent status 是 agent 自省的系统事实：模型已经在第一轮 RUN 里拿到了
 * 完整状态，再让它跑第二轮终答只会重复 RUN（r112e 实测 round 3 仍输出
 * 同一条 /agent status，白烧 426 s）。这里直接把工具输出的第一段状态
 * 收口成终答；自身命令清单等细节仍留在历史里可查，不塞进 512 字节终答。 */
static void main_tool_make_agent_answer(const char *out)
{
    if (!out || !*out) return;
    const char *p = out;
    while (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') p++;
    if (!strncmp(p, "AI> ", 4)) p += 4;
    const char *e = strstr(p, "。自身命令");
    size_t n = e ? (size_t)(e - p + 3) : strlen(p);
    if (n >= sizeof(g_mt.final_text)) n = sizeof(g_mt.final_text) - 1;
    n = utf8_prefix_len(p, n);
    snprintf(g_mt.final_text, sizeof(g_mt.final_text), "%.*s", (int)n, p);
    logline("main tool /agent status -> deterministic answer (%zu bytes)", strlen(g_mt.final_text));
}

/* 1.5B 在 TCG 上对 /skill list 这种 600 字节截断清单会数错（r113a 首轮
 * 自己答“builtin commands: 2”，实际清单头是 25 个）。清单头现在直接带
 * 总数，问“多少个内置命令”时不再让模型数被截断的行，直接收口。 */
static int main_tool_wants_skills(void)
{
    const char *q = g_mt.base;
    return (strcasestr(q, "builtin") || strcasestr(q, "skill") ||
            strcasestr(q, "command") || strstr(q, "命令")) &&
           (strcasestr(q, "how many") || strcasestr(q, "count") ||
            strstr(q, "多少") || strstr(q, "几个"));
}

/* /skill list 第一行现在是“内置命令（共 N 个）：”；只认这个确定性头部，
 * 不从可能被 600 字节截断的正文里数行。 */
static void main_tool_make_skills_answer(const char *out)
{
    if (!out || !*out || !main_tool_wants_skills()) return;
    const char *p = strstr(out, "内置命令");
    if (!p) return;
    const char *c = strstr(p, "共");
    int n = 0;
    if (!c || sscanf(c, "共 %d 个", &n) != 1 || n <= 0) return;
    char add[96];
    snprintf(add, sizeof(add), "内置命令 %d 个。", n);
    size_t used = strlen(g_mt.final_text);
    if (used + strlen(add) + 1 >= sizeof(g_mt.final_text)) return;
    snprintf(g_mt.final_text + used, sizeof(g_mt.final_text) - used, "%s", add);
    g_mt.fact_skills = 1;
    logline("main tool /skill list -> deterministic answer count=%d", n);
}

/* “根目录第一个条目”同样是可解析事实：`ls -l /` 跳过 total 行后的第一行，
 * 最后一个字段是名字；`ls /` 的第一列是名字。只用来救慢机器上第二轮
 * 600 s prefill，不改变普通“列目录”问题的模型回答路径。 */
static int main_tool_wants_root(void)
{
    const char *q = g_mt.base;
    return (strcasestr(q, "root") || strstr(q, "根目录")) &&
           (strcasestr(q, "first") || strcasestr(q, "entry") ||
            strstr(q, "第一条") || strstr(q, "第一"));
}

/* 问“根目录有多少条目”时，1.5B 会自己给 `ls / | head -n 3`（r114a 实测），
 * 这时只拿回前三行，既不知道总数，也会把“已知信息：bin”当终答。计数必须
 * 从完整 `ls /` 结果里算，所以执行前把只用于截行的 `| head` 去掉；只对
 * 精确的根目录列表生效，`ls /bin`、`ls /tmp | head` 等不改。 */
static int main_tool_wants_ls_count(void)
{
    const char *q = g_mt.base;
    return strcasestr(q, "how many entries") ||
           strcasestr(q, "number of entries") ||
           strcasestr(q, "count entries") ||
           strcasestr(q, "how many files") ||
           strcasestr(q, "how many directories") ||
           strcasestr(q, "how many items") ||
           strstr(q, "多少个条目") || strstr(q, "多少条目") ||
           strstr(q, "几个条目") || strstr(q, "多少个文件");
}

static void main_tool_normalize_ls(const char *in, char *out, size_t cap)
{
    out[0] = 0;
    if (!in || !*in) return;
    const char *rest = NULL;
    const char *base = NULL;
    if (!strncmp(in, "ls -l /", 7)) {
        /* 计数问题不能靠长格式：`ls -l /` 的 600 字节输出先被截断，r114c
         * 实测只能数到 9 条，而实际根目录是 15 条。计数时改跑紧凑 `ls /`。 */
        base = main_tool_wants_ls_count() ? "ls /" : "ls -l /";
        rest = in + 7;
    }
    else if (!strncmp(in, "ls /", 4)) { base = "ls /"; rest = in + 4; }
    if (base) {
        while (*rest == ' ' || *rest == '\t') rest++;
        if (!*rest || *rest == '|') {
            snprintf(out, cap, "%s", base);
            return;
        }
    }
    snprintf(out, cap, "%s", in);
}

static void main_tool_make_ls_answer(const char *cmd, const char *out)
{
    if (!cmd || !out || !*out) return;
    int longfmt = !strcmp(cmd, "ls -l /");
    if (!longfmt && strcmp(cmd, "ls /")) return;
    if (!main_tool_wants_root() && !main_tool_wants_ls_count()) return;

    char buf[MAIN_TOOL_OUT];
    snprintf(buf, sizeof(buf), "%s", out);
    char names[3][80];
    int n_names = 0, count = 0;
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        while (*line == ' ' || *line == '\t' || *line == '\r') line++;
        if (longfmt && !strncmp(line, "total ", 6)) {
            line = strtok_r(NULL, "\n", &save);
            continue;
        }
        char *sp = NULL;
        char *tok[16];
        int nt = 0;
        char *t = strtok_r(line, " \t\r", &sp);
        while (t && nt < (int)(sizeof(tok) / sizeof(tok[0]))) {
            tok[nt++] = t;
            t = strtok_r(NULL, " \t\r", &sp);
        }
        /* ls -l 至少 8 个字段；遇到符号链接 "name -> target" 取箭头前名字。 */
        if (longfmt && nt < 8) { line = strtok_r(NULL, "\n", &save); continue; }
        if (nt < 1) { line = strtok_r(NULL, "\n", &save); continue; }
        const char *nm = longfmt ? tok[nt - 1] : tok[0];
        if (longfmt) {
            for (int k = 1; k < nt; k++)
                if (!strcmp(tok[k], "->") && k > 0) { nm = tok[k - 1]; break; }
        }
        if (!nm || !*nm) { line = strtok_r(NULL, "\n", &save); continue; }
        count++;
        if (n_names < 3) {
            snprintf(names[n_names], sizeof(names[n_names]), "%s", nm);
            n_names++;
        }
        line = strtok_r(NULL, "\n", &save);
    }
    if (count <= 0) return;

    char add[320];
    if (main_tool_wants_ls_count()) {
        if (n_names >= 3)
            snprintf(add, sizeof(add), "根目录共 %d 个条目，前三个：%s、%s、%s。",
                     count, names[0], names[1], names[2]);
        else if (n_names == 2)
            snprintf(add, sizeof(add), "根目录共 %d 个条目，前两个：%s、%s。",
                     count, names[0], names[1]);
        else
            snprintf(add, sizeof(add), "根目录共 %d 个条目：%s。", count, names[0]);
    } else {
        snprintf(add, sizeof(add), "根目录第一个条目：%s。", names[0]);
    }
    size_t used = strlen(g_mt.final_text);
    if (used + strlen(add) + 1 >= sizeof(g_mt.final_text)) return;
    snprintf(g_mt.final_text + used, sizeof(g_mt.final_text) - used, "%s", add);
    g_mt.fact_root = 1;
    logline("main tool %s -> deterministic answer count=%d root=%s", cmd, count, names[0]);
}

/* df -h / 的表格列语义固定：Filesystem Size Used Avail Use% Mounted on。
 * 1.5B 在终答轮会把 Size 和 Avail 混读（本轮 r106a 实测把 0 可用读成 1.1G），
 * 对这种一眼可解析的系统事实直接用工具结果收口，避免模型采样波动。 */
static void main_tool_make_df_answer(const char *out)
{
    char buf[MAIN_TOOL_OUT];
    snprintf(buf, sizeof(buf), "%s", out ? out : "");
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);
    while (line) {
        char *sp = NULL;
        char *tok[10];
        int nt = 0;
        char *t = strtok_r(line, " \t\r", &sp);
        while (t && nt < (int)(sizeof(tok) / sizeof(tok[0]))) {
            tok[nt++] = t;
            t = strtok_r(NULL, " \t\r", &sp);
        }
        if (nt >= 6 && !strcmp(tok[nt - 1], "/")) {
            const char *size  = tok[nt - 5];
            const char *used  = tok[nt - 4];
            const char *avail = tok[nt - 3];
            const char *usep  = tok[nt - 2];
            if (strchr(usep, '%')) {
                snprintf(g_mt.final_text, sizeof(g_mt.final_text),
                         "根分区使用率为%s，已用%s，可用%s。", usep, used, avail);
                logline("main tool df -> deterministic answer size=%s used=%s avail=%s use=%s",
                        size, used, avail, usep);
                return;
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
}

static void main_tool_prompt(char *out, size_t cap)
{
    /* 工具输出可能含中文，也可能被 600 字节缓冲截断；发送前统一收口，
     * 避免半截 UTF-8 触发 llama-server 的 HTTP 400。 */
    utf8_sanitize(g_mt.ctx);
    utf8_sanitize(g_mt.digest);
    char done[420] = "";
    size_t dl = 0;
    for (int i = 0; i < g_mt.ndone && dl + 1 < sizeof(done); i++) {
        snprintf(done + dl, sizeof(done) - dl, "%s%s",
                 i ? ", " : "", g_mt.done[i]);
        dl += strlen(done + dl);
    }
    if (g_mt.round == 0 && !g_mt.force_final)
        snprintf(out, cap, "%s\n问题：%s", g_mt.sys, g_mt.base);
    else if (!g_mt.force_final && g_mt.round + 1 < MAIN_TOOL_ROUNDS)
        /* 第九十六轮的旧提示在第一次工具后就写“给出最终答复，不要再说 RUN”，
         * 1.5B 会照字面收尾，四轮工具链永远到不了第二轮。中间轮必须允许
         * “还需要信息就再给一条 RUN”，只有最后一轮才强制收口。
         * 第一百零二轮实测：模型在第二轮会重复已执行过的 uname，白烧 529 s；
         * 这里把已执行命令单独列出来，并在执行器里对重复命令做历史去重。
         * 第一百零三轮：最后一轮仍带 g_mt.sys 的“输出 RUN”规则，和“不要 RUN”
         * 互相打架；终答只保留结果，不再带工具调用提示。 */
        snprintf(out, cap,
                 "%s\n问题：%s\n已执行工具结果：\n%s\n已执行命令：%s\n"
                 "如果还需要系统信息，只输出一行 RUN: <命令>，一次一条；"
                 "不要重复已执行过的命令。如果信息已足够，给出最终答复。",
                 g_mt.sys, g_mt.base, g_mt.ctx, done[0] ? done : "（无）");
    else {
        /* 系统信息三件套（/version、/model、uname -r）有固定收口模板：
         * 宿主实测 1.5B 在 170 token 的短提示下能一次答出版本、模型、内核；
         * 用 253 token 的长提示也能答对，但 TCG 上逼近 600 s 超时。其他问题
         * 仍走通用“只依据工具结果回答”，不把系统检查模板强加给所有任务。 */
        int sysinfo = main_tool_has_sysinfo();
        if (sysinfo)
            snprintf(out, cap,
                     "最终答复：一行中文，必须同时写出版本、模型名、内核三项；"
                     "不写 CPU、内存或其他；不要 RUN。\n"
                     "问题：AgentOS 版本、当前模型文件名、内核版本分别是什么？\n"
                     "已执行工具结果：\n%s\n",
                     g_mt.digest);
        else
            snprintf(out, cap,
                     "最终答复。只能使用下面的工具结果回答原问题；"
                     "不要写工具结果之外的信息；不要输出 RUN；"
                     "已成功执行过的命令不要重复执行。\n"
                     "问题：%s\n已执行工具结果：\n%s\n已执行命令：%s\n",
                     g_mt.base, g_mt.digest, done[0] ? done : "（无）");
    }
    out[cap - 1] = 0;
    /* 最后一道收口：不管前面的工具输出/摘要/拼接哪一步漏了半截字节，
     * 发出去的 JSON 都必须是合法 UTF-8。 */
    utf8_sanitize(out);
    logline("main tool prompt round=%d len=%zu ctx=%zu sys=%zu q=%zu done=%d",
            g_mt.round, strlen(out), strlen(g_mt.ctx), strlen(g_mt.sys),
            strlen(g_mt.base), g_mt.ndone);
}

/* 执行模型要的 RUN，把结果塞进上下文，并给用户留一行可核对记录。
 * 返回 >0 表示还要再请求一次模型（有新命令，或只有重复命令、已切到终答）；
 * 0 表示没有 RUN，当前输出就是终答。 */
static int main_tool_run(ui_state_t *s, const char *ans)
{
    char cmds[4][300];
    int nc = tool_collect_runs(ans, cmds, 4);
    int ran = 0, dup = 0;
    for (int i = 0; i < nc; i++) {
        if (strlen(g_mt.ctx) + 400 >= sizeof(g_mt.ctx)) break;
        char line[420];
        char exec_cmd[300];
        main_tool_normalize_ls(cmds[i], exec_cmd, sizeof(exec_cmd));
        if (strcmp(cmds[i], exec_cmd))
            logline("main tool normalize %s -> %s", cmds[i], exec_cmd);

        int seen = 0;
        for (int d = 0; d < g_mt.ndone; d++)
            if (!strcmp(g_mt.done[d], exec_cmd)) { seen = 1; break; }
        /* 已经产出确定性终答后，模型还可能在同一条答复里继续编后续 RUN
         * （r113b 的 `3 builtin commands`、`/etc is the first root entry`）。
         * 只允许继续执行“本题还需要、且能补确定性事实”的那一条；其余一律
         * 跳过，避免把猜测命令送进 shell。 */
        if (g_mt.final_text[0]) {
            int need_s = main_tool_wants_skills() && !g_mt.fact_skills;
            int need_r = main_tool_wants_root() && !g_mt.fact_root;
            int allow = (need_s && !strcmp(exec_cmd, "/skill list")) ||
                        (need_r && (!strcmp(exec_cmd, "ls -l /") || !strcmp(exec_cmd, "ls /")));
            if (!allow || seen) {
                snprintf(line, sizeof(line), "AI> 工具跳过（已有确定性终答）：%.220s", cmds[i]);
                ui_hist_add(s, line, C_DIM);
                logline("main agent RUN %s skipped=after-final", cmds[i]);
                break;
            }
            seen = 0;
        }
        if (seen) {
            snprintf(line, sizeof(line), "AI> 工具跳过（已执行过）：%.220s", cmds[i]);
            ui_hist_add(s, line, C_DIM);
            snprintf(g_mt.ctx + strlen(g_mt.ctx), sizeof(g_mt.ctx) - strlen(g_mt.ctx),
                     "[工具] $ %s\n（此前已执行，结果见上方；不要重复）\n", exec_cmd);
            logline("main agent RUN %s skipped=dup", cmds[i]);
            dup++;
            continue;
        }

        snprintf(line, sizeof(line), "AI> RUN: %.240s", cmds[i]);
        ui_hist_add(s, line, C_ACCENT);

        char out[MAIN_TOOL_OUT]; out[0] = 0;
        long ms = 0; int trunc = 0, internal = 0;
        int rc = agent_exec_one(s, exec_cmd, out, sizeof(out), 60000, &ms, &trunc, &internal);
        /* 中文命令输出可能被工具/捕获缓冲按字节截断；先按码点修尾，再交给
         * 摘要、上下文和下一次模型请求。r112b 的 /agent status 就是在这里
         * 把“线程 4，历史…”切成了半截，第二轮 prompt 被 llama-server 400。 */
        utf8_sanitize(out);
        if (trunc) {
            size_t l = strlen(out);
            if (l + 24 < sizeof(out)) snprintf(out + l, sizeof(out) - l, "\n…（输出截断）");
        }

        char first[260] = "（无输出）";
        if (out[0]) {
            const char *p = out;
            while (*p == '\n' || *p == ' ') p++;
            size_t l = 0;
            while (p[l] && p[l] != '\n' && l + 1 < sizeof(first)) { first[l] = p[l]; l++; }
            first[l] = 0;
            if (!first[0]) snprintf(first, sizeof(first), "（无输出）");
        }
        snprintf(line, sizeof(line), "AI> 工具%s rc=%d %ldms：%.180s",
                 internal ? "(内置)" : "", rc, ms, first);
        ui_hist_add(s, line, rc == 0 ? C_TEXT : C_WARN);

        /* 终答只带每个工具的有界多行摘要，不再把 600 字节原始输出整段塞回去。
         * 宿主实测：完整 ctx 的终答 prompt 要 290 token，TCG 上超过 600 s；
         * 但只留第一行会把 df -h 第二行的使用率、ls 的其余目录全部丢掉，
         * 1.5B 只能重复执行同一条命令。现在保留前 10 行/360 字节，
         * 系统信息三件套仍按首行解析，其他工具也能读到正文。 */
        main_tool_digest_add(exec_cmd, out);
        if (nc == 1 && rc == 0 && !strcmp(exec_cmd, "df -h /"))
            main_tool_make_df_answer(out);
        else if (nc == 1 && rc == 0 && !strcmp(exec_cmd, "free -m"))
            main_tool_make_free_answer(out);
        else if (rc == 0 && main_tool_wants_ip() &&
                 (!strcmp(exec_cmd, "ip addr") || !strcmp(exec_cmd, "ip addr show")))
            main_tool_make_ip_answer(out);
        else if (rc == 0 && !strcmp(exec_cmd, "/skill list"))
            main_tool_make_skills_answer(out);
        else if (rc == 0 && (!strcmp(exec_cmd, "ls -l /") || !strcmp(exec_cmd, "ls /")))
            main_tool_make_ls_answer(exec_cmd, out);
        else if (rc == 0 && !strcmp(exec_cmd, "/agent status"))
            main_tool_make_agent_answer(out);

        /* 按码点截断：旧代码用 %.*s 硬切 300 字节，中文会在中间断成半截；
         * 这段半截字节进上下文后，下一轮 JSON 请求会被 llama-server 400。 */
        size_t on = utf8_prefix_len(out, (size_t)MAIN_TOOL_OUT / 2);
        snprintf(g_mt.ctx + strlen(g_mt.ctx), sizeof(g_mt.ctx) - strlen(g_mt.ctx),
                 "[工具 #%d] $ %s\n退出码=%d 耗时=%ldms%s\n%.*s\n",
                 ++g_mt.tools, exec_cmd, rc, ms, trunc ? "（输出已截断）" : "",
                 (int)on, out);
        if (g_mt.ndone < (int)(sizeof(g_mt.done) / sizeof(g_mt.done[0])))
            snprintf(g_mt.done[g_mt.ndone++], sizeof(g_mt.done[0]), "%s", exec_cmd);
        logline("main agent RUN %s rc=%d %ldms internal=%d exec=%s out=%.100s",
                cmds[i], rc, ms, internal, exec_cmd, first);
        ran++;
        /* 单工具已产出确定性事实时，模型后面凭猜测补出的 RUN 不必执行；
         * 但模型一次明确给出多条（例如 /skill list + ls -l /）时不能在这里
         * 截断，否则第二个问题的结果永远拿不到。多工具走完整批，最后统一收口。 */
        if (g_mt.final_text[0] && nc == 1) break;
    }
    if (ran) {
        g_mt.round++;
        /* 模型一次给出 3 条 RUN（解析器上限）说明它已经把整段步骤批量规划完；
         * 再问一轮“还需要吗”只会得到重复命令。直接切终答，既省一轮 10 分钟级
         * 的 prefill，也让最后一轮只读结果、不再被 RUN 规则干扰。 */
        if (nc >= 3) {
            g_mt.force_final = 1;
            g_mt.round = MAIN_TOOL_ROUNDS - 1;
            if (main_tool_has_sysinfo()) {
                main_tool_make_sysinfo_answer();
                if (g_mt.final_text[0])
                    logline("main tool sysinfo -> deterministic answer (%zu bytes)", strlen(g_mt.final_text));
            }
            logline("main tool batch=%d -> force final", nc);
        }
        return ran;
    }
    if (dup) {
        /* 这一轮没有新命令，只有历史重复：再问一次只会把同样的 RUN 烧掉几百秒。
         * 直接切到终答提示，既保留已执行结果，也不让重复命令占掉真实工具轮。 */
        g_mt.force_final = 1;
        g_mt.round = MAIN_TOOL_ROUNDS - 1;
        return 1;
    }
    return 0;
}


/* 到最后一轮时，只有模型还在要 RUN 才需要提示“未再执行”；
 * 正常终答（不带 RUN）不能再被这句旧提示盖住。 */
static int main_tool_answer_wants_run(const char *ans)
{
    char cmds[4][300];
    return tool_collect_runs(ans, cmds, 4) > 0;
}

static ask_job_t g_ask;
static int  g_ask_busy = 0;
/* 远端推理增量的显示基线：流式期间反复从 hist[base] 重画整段推理，
 * 避免每个 SSE 片段都追加一行、最后收尾时又重复一遍。 */
static int  g_live_base = -1;
static uint64_t g_live_last_draw = 0;
static char g_live_text[8192];
static size_t g_live_len = 0;
static char g_live_answer_text[8192];
static size_t g_live_answer_len = 0;

/* 第六十七轮：装载任务的结构。engine_load_begin 只 fork 不等待，主循环每轮 poll 一次；
 * 装载过程中 Ctrl+C 直接 SIGTERM 掉自己 fork 的 llama-server。
 * g_pend_q 存"装完要接着问的那句话"，g_resume 让 submit_turn 别再写一遍"你>"。 */
static eng_load_t g_load;
static char g_pend_q[256];
static int  g_resume = 0;
static int  g_ld_tried_base = 0;

/* 第七十六轮：状态栏的后端口径要跟着事实走。
 * 开局 probe 只等 5 s，装不完就写"loading"，更早的版本还会写"engine-fail"；
 * 一旦真的答出话来，就不能继续挂着这句错话（用户看到红字会以为整机不能用）。
 * 第九十四轮：AGO_SKIP_PROBE 根本不启动探测，"CPU xN - 探测中（后台）"没人收尾；
 * 装载完成/答完后同样要改成 ready，否则顶栏与底栏互相矛盾。 */
static void backend_note_ready(ui_state_t *s)
{
    if (!s) return;
    if (s->backend[0] == 0 || strstr(s->backend, "engine-fail") ||
        strstr(s->backend, "loading") || strstr(s->backend, "no-model") ||
        strstr(s->backend, "探测中")) {
        long nc = sysconf(_SC_NPROCESSORS_ONLN);
        if (nc < 1) nc = 1;
        snprintf(s->backend, sizeof(s->backend), "CPU x%ld - ready", nc);
    }
}

/* 第八十六轮：底栏状态不能"撒谎"。预热装载还在进行时，底栏原来一律写
 * "就绪 - 回车发送"，用户看到"就绪"就会以为能立刻答，实际第一条问题要等装载完。
 * 这里把"装载中"与否做成唯一口径，首屏、后端探测回调都走它。 */
static void ui_status_idle(ui_state_t *s, const char *why)
{
    if (!s) return;
    if (g_load_busy) ui_set_status(s, "装载引擎…（后台预热中，装完可直接提问）");
    else if (why && *why) ui_set_status(s, "就绪 - %s", why);
    else ui_set_status(s, "就绪 - 回车发送");
}

/* 第八十八轮：右上角全部要真实数字。显存读 sysfs（AMD 的 mem_info_vram_* 是稳定接口）；
 * 没有可读的显存信息（纯 CPU / NVIDIA 无此 sysfs）就保持 0/0，界面显示 "VRAM -"，不编数字。 */
static void vram_refresh(ui_state_t *s)
{
    s->vram_used_mb = 0; s->vram_total_mb = 0;
    for (int card = 0; card < 4; card++) {
        char pu[96], pt[96];
        snprintf(pu, sizeof(pu), "/sys/class/drm/card%d/device/mem_info_vram_used", card);
        snprintf(pt, sizeof(pt), "/sys/class/drm/card%d/device/mem_info_vram_total", card);
        long long u = -1, t = -1;
        FILE *fu = fopen(pu, "r"); FILE *ft = fopen(pt, "r");
        if (fu) { if (fscanf(fu, "%lld", &u) != 1) u = -1; fclose(fu); }
        if (ft) { if (fscanf(ft, "%lld", &t) != 1) t = -1; fclose(ft); }
        if (t > 0) {
            s->vram_used_mb = (int)((u > 0 ? u : 0) / 1048576);
            s->vram_total_mb = (int)(t / 1048576);
            return;
        }
    }
}

/* 主循环每轮调用：子进程结束就把答复画上去，返回 1 表示本轮画过 */
static int ask_poll_ui(ui_state_t *s, fb_t *fb, text_t *tx, int have_font)
{
    if (!g_ask_busy) return 0;
    /* 第八十八轮：推理进行中就从进度文件读 tokens/耗时，右上角显示实时吞吐。
     * 原来 tok/s、ctx 一直是 0，等于三个数字都是摆设。 */
    { static long last_draw;
      char pp[160];
      snprintf(pp, sizeof(pp), "%s.prog", g_ask.outpath);
      FILE *pf = fopen(pp, "r");
      if (pf) {
          char k[4] = {0}; long a = 0, b = 0, c0 = 0; double d = 0;
          if (fscanf(pf, "%3s", k) == 1) {
              static int prog_logged;
              if (!strcmp(k, "T") && fscanf(pf, " %ld %ld", &a, &b) == 2) {
                  if (!prog_logged) { prog_logged = 1; logline("状态栏: 读到进度文件 %s（%ld token / %ld ms）", pp, a, b); }
                  if (b > 100) s->tok_s = (float)((double)a * 1000.0 / (double)b);
                  s->ctx_used = (int)a;          /* 生成阶段先按已出 token 走，结束时用 timings 校正 */
                  s->ctx_total = engine_ctx_total();
                  vram_refresh(s);
                  long now = (long)ETICK();
                  if (now - last_draw > 150) {
                      last_draw = now;
                      ui_set_status(s, "推理中… %ld token · %.2f tok/s（Ctrl+C 中断）", a, s->tok_s);
                      if (have_font) ui_render(fb, tx, s);
                  }
              } else if (!strcmp(k, "F") && fscanf(pf, " %ld %ld %ld %lf", &a, &b, &c0, &d) == 4) {
                  s->ctx_used = (int)(a + b + c0);   /* cache_n + prompt_n + pred_n（引擎自报） */
                  s->ctx_total = engine_ctx_total();
                  if (d > 0) s->tok_s = (float)d;
              }
          }
          fclose(pf);
      }
      if (s->ctx_total <= 0) s->ctx_total = engine_ctx_total();
    }
    static char A[8192];
    char R[8192];
    int live_drawn = 0;
    /* 远端 reasoning 与正文回答分别由 remote.c 边收边写；本地引擎没有这两个文件。
     * 每次从基线重画整段，而不是追加片段，收尾时才能用最终文本干净替换。 */
    if (g_ask.livepath[0]) {
        char LR[8192] = {0}, LA[8192] = {0};
        size_t ln = 0, an = 0;
        FILE *lf = fopen(g_ask.livepath, "r");
        if (lf) {
            ln = fread(LR, 1, sizeof(LR) - 1, lf);
            fclose(lf);
            LR[ln] = 0;
        }
        if (g_ask.liveanswer[0]) {
            FILE *af = fopen(g_ask.liveanswer, "r");
            if (af) {
                an = fread(LA, 1, sizeof(LA) - 1, af);
                fclose(af);
                LA[an] = 0;
            }
        }
        if (ln > 0 || an > 0) {
            if (g_live_base < 0) {
                g_live_base = s->hist.n;
                g_live_last_draw = 0;
                g_live_len = 0;
                g_live_text[0] = 0;
                g_live_answer_len = 0;
                g_live_answer_text[0] = 0;
            }
            int changed = 0;
            if (ln != g_live_len || (ln && memcmp(LR, g_live_text, ln) != 0)) {
                memcpy(g_live_text, LR, ln);
                g_live_text[ln] = 0;
                g_live_len = ln;
                changed = 1;
            }
            if (an != g_live_answer_len || (an && memcmp(LA, g_live_answer_text, an) != 0)) {
                memcpy(g_live_answer_text, LA, an);
                g_live_answer_text[an] = 0;
                g_live_answer_len = an;
                changed = 1;
            }
            if (changed) {
                if (s->hist.n < g_live_base) g_live_base = s->hist.n;
                s->hist.n = g_live_base;
                ui_hist_set_transient(1);
                if (g_live_len) render_reasoning(s, g_live_text);
                if (g_live_answer_len) render_answer(s, g_live_answer_text);
                ui_hist_set_transient(0);
                long now = (long)ETICK();
                if (now - (long)g_live_last_draw >= 150) {
                    g_live_last_draw = (uint64_t)now;
                    ui_set_status(s, g_live_answer_len
                                  ? "生成中…（回答增量，Ctrl+C 中断）"
                                  : "思考中…（推理增量，Ctrl+C 中断）");
                    if (have_font) ui_render(fb, tx, s);
                }
                live_drawn = 1;
            }
        }
    }
    int r = engine_ask_poll(&g_ask, A, sizeof(A));
    if (r == 0) return live_drawn;
    long dt = (long)ETICK() - g_ask.t0;
    g_ask_busy = 0;
    /* 去掉流式期间的临时重画，下面用最终推理原文重画一次。 */
    if (g_live_base >= 0 && s->hist.n > g_live_base) s->hist.n = g_live_base;
    g_live_base = -1;
    g_live_len = 0;
    g_live_text[0] = 0;
    g_live_answer_len = 0;
    g_live_answer_text[0] = 0;
    if (engine_ask_take_reasoning(&g_ask, R, sizeof(R))) render_reasoning(s, R);
    if (g_ask.pps > 0)   s->tok_s = (float)g_ask.pps;        /* 引擎自报 decode 速度，不是估算 */
    if (g_ask.ctx_tokens > 0) s->ctx_used = (int)g_ask.ctx_tokens;
    s->ctx_total = engine_ctx_total();
    if (r < 0) {
        g_mt.active = 0;
        ui_hist_add(s, "AI> 问答子进程异常（看串口 engine 行）", C_WARN);
    } else {
        logline("chat done bytes=%zu dt=%ldms text=%.60s", strlen(A), dt, A);
        /* 第九十六轮：先看模型是不是要工具。还有轮次就执行、带着结果再问；
         * 没有 RUN 或轮次用完才把这段当终答画出来。 */
        if (g_mt.active && g_mt.round + 1 < MAIN_TOOL_ROUNDS) {
            int ran = main_tool_run(s, A);
            if (ran > 0 && g_mt.final_text[0]) {
                /* 确定性终答已齐（系统信息三件套或 df -h /）：直接按工具结果落一行，
                 * 不再让 1.5B 跑一次会随机丢字段/读错列的终答请求。 */
                logline("main tool deterministic answer (async) bytes=%zu", strlen(g_mt.final_text));
                render_answer(s, g_mt.final_text);
                chat_ctx_add(g_mt.base, g_mt.final_text);
                g_mt.active = 0;
                s->busy = 0;
                backend_note_ready(s);
                ui_set_status(s, "就绪 - %ld ms", dt);
                if (have_font) ui_render(fb, tx, s);
                return 1;
            }
            if (ran > 0) {
                char qbuf[MAIN_TOOL_PROMPT];
                main_tool_prompt(qbuf, sizeof(qbuf));
                int rc = engine_ask_start(&g_ep, g_mt.model, qbuf, 96,
                                          g_mt.threads, &g_ask, g_mt.ask_ms);
                logline("main tool round %d -> 再问（%d 条，结果 %zu 字节）rc=%d",
                        g_mt.round, ran, strlen(g_mt.ctx), rc);
                if (rc == 0) {
                    g_ask_busy = 1;
                    s->busy = 1;
                    ui_set_status(s, "工具完成，继续推理…（Ctrl+C 中断）");
                    if (have_font) ui_render(fb, tx, s);
                    return 1;
                }
                ui_hist_add(s, "AI> 工具已执行，但后续推理起不来（看串口）", C_WARN);
            }
        }
        if (g_mt.active && g_mt.round + 1 >= MAIN_TOOL_ROUNDS) {
            if (main_tool_answer_wants_run(A)) {
                ui_hist_add(s, "AI> （已到工具轮上限，上面这段未再执行）", C_DIM);
            } else {
                logline("main tool final answer no RUN -> no round-limit warning (async)");
            }
        }
        g_mt.active = 0;
        render_answer(s, A);
        chat_ctx_add(g_mt.base, A);
        backend_note_ready(s);
        vram_refresh(s);
    }
    s->busy = 0;
    ui_set_status(s, "就绪 - %ld ms", dt);
    if (have_font) ui_render(fb, tx, s);
    return 1;
}

/* 主循环每轮调用：装载任务结束就接着把问题发出去（返回 1 表示本轮有更新） */
static int load_poll_ui(ui_state_t *s, fb_t *fb, text_t *tx, int have_font)
{
    if (!g_load_busy) return 0;
    if (!engine_load_poll(&g_load)) return 0;
    long dt = (long)ETICK() - g_load.t0;

    if (g_load.rc == -2) {
        /* 第七十六轮：-2 = "还没装完"（引擎进程还活着，只是 /health 还没 200）。
         * 原来这里一律按失败处理，于是 TCG 里 0.5B 装 140 s、AGO_ENGINE_WAIT 给 20 s 的机器
         * 会在装到 20 s 时就被判"引擎装载失败"，可 2 分钟后又真的能答。
         * 现在重新挂一个"只等不 fork"的等待（engine_load_begin 看到端口已绑就只等，不会再 fork），
         * 真正的死路（进程没了/端口空出来起不来）在 begin 里会走 fork 并照常报失败。 */
        logline("装载 rc=-2（仍在装）→ 再挂一轮等待，已等 %ld s", dt / 1000);
        if (engine_load_begin(&g_load, g_load.model, g_load.threads, 240000) == 0
            && !engine_load_poll(&g_load)) {
            if (g_load.pid > 0) g_ep.pid = g_load.pid;
            ui_set_status(s, "装载引擎…（仍在后台装载，已等 %ld s）", dt / 1000);
            if (have_font) ui_render(fb, tx, s);
            return 1;
        }
        if (g_load.rc != 0) {   /* 重新挂的这轮也失败了：落到下面的失败分支 */
            logline("重新等待后仍失败 rc=%d status=%d", g_load.rc, g_eng_status);
        }
    }

    if (g_load.rc != 0 && !g_ld_tried_base) {
        /* 第五十六轮的老逻辑搬到这里：后端起不来先退 CPU 基线再装一次，
         * 真机上"选错变体/库版本不对"是唯一会让整机变砖的失败模式 */
        int first = engine_reap(&g_ep);
        g_ld_tried_base = 1;
        if (backend_fallback_cpu(&g_ep)) {
            logline("装载失败（status=%d）→ 退到 CPU 基线重装", first);
            g_ep_ready = 0;
            if (engine_load_begin(&g_load, g_load.model, g_load.threads, g_load.timeout_ms) == 0
                && !engine_load_poll(&g_load)) {
                g_ep.pid = g_load.pid;
                ui_set_status(s, "基线重装引擎…（Ctrl+C 取消）");
                if (have_font) ui_render(fb, tx, s);
                return 1;
            }
        } else {
            logline("装载失败 status=%d，且退不到基线（GGML_BACKEND_PATH 不在 /backends/ 下或无 base）", first);
        }
    }
    g_load_busy = 0;

    if (g_load.rc != 0) {
        logline("装载 FAILED rc=%d status=%d（详见 /tmp/.srv.log、/tmp/.exec_err）", g_load.rc, g_eng_status);
        { FILE *sf = fopen("/tmp/.srv.log", "r");
          if (sf) { char fl[512]; size_t n = fread(fl, 1, sizeof(fl) - 1, sf); fl[n] = 0;
                    for (char *q = fl; *q; q++) if (*q == '\n') *q = ' ';
                    logline("  srv.log: %.400s", fl); fclose(sf); } }
        ui_hist_add(s, "AI> 引擎装载失败（看 /tmp/.srv.log）", C_WARN);
        s->busy = 0; ui_set_status(s, "引擎失败");
        if (have_font) ui_render(fb, tx, s);
        return 1;
    }
    g_ep.pid = g_load.pid;
    g_ep_ready = 1;
    backend_note_ready(s);   /* 第八十六轮：顶栏从 loading/空 变成 CPU xN - ready */
    s->ctx_total = engine_ctx_total();
    vram_refresh(s);         /* 第八十八轮：装载完成后显存才有真实占用 */
    logline("装载完成 pid=%d 用时 %ld ms，接着问：%s", (int)g_ep.pid, dt, g_pend_q);
    s->busy = 0;
    ui_set_status(s, "就绪 - 装载 %ld ms", dt);
    snprintf(s->input, sizeof(s->input), "%s", g_pend_q);
    s->icur = (int)strlen(s->input);
    g_resume = 1;
    /* 第八十六轮实测缺陷：装载完成时界面还停在"装载中"。
     * 因为接下来 submit_turn 在"没有待问的话"时会第一行就 return，
     * 全屏重绘根本没发生，状态栏字符串改了但屏幕没刷新。
     * 这里先画一帧，把顶栏 ready / 底栏"就绪 - 装载 X ms"真正落到屏幕上。 */
    if (have_font) ui_render(fb, tx, s);
    submit_turn(s, fb, tx, have_font);
    return 1;
}

/* 把输入行交给引擎，回答写进历史区 */
static void submit_turn(ui_state_t *s, fb_t *fb, text_t *tx, int have_font)
{
    if (!s->input[0]) return;
    /* UI 历史是显示层，不再每 24 行就压：模型上下文由 g_chat_ctx 独立保留，
     * 窗口只在接近 UI_MAXHIST 时才把最早一段压进 memory.log，避免滚动条丢早期内容。 */
    if (s->hist.n > 480)
        ctx_compress((unsigned char *)&s->hist.text[0][0], UI_MAXHIST, (int)sizeof(s->hist.text[0]), &s->hist.n, 400);
    char q[256];
    snprintf(q, sizeof(q), "%s", s->input);
    /* 脚本化自测用：一个输入行里用 ";;" 分隔多条命令，按顺序各走一遍同一 dispatch。
     * 真机上 UI 一次只提交一行，这个分支不会触发（AGO_CMD 才会塞进来）。 */
    if (strstr(q, ";;") && !s->busy) {
        char seq[512];
        snprintf(seq, sizeof(seq), "%s", q);
        char *cur = seq, *next;
        while (cur && *cur) {
            next = strstr(cur, ";;");
            if (next) { *next = 0; next += 2; }
            while (*cur == ' ') cur++;
            if (cur[0]) {
                snprintf(s->input, sizeof(s->input), "%s", cur);
                submit_turn(s, fb, tx, have_font);
            }
            cur = next;
        }
        s->input[0] = 0;
        return;
    }
    /* 斜杠命令：不走模型，直接执行（见上面 cmd_*） */
    if (q[0] == '/') {
        snprintf(s->input, sizeof(s->input), "%s", q);
        s->input[0] = 0; s->pinyin[0] = 0; s->ncand = 0;
        {   char hh[300];
            snprintf(hh, sizeof(hh), "你> %s", q);
            ui_hist_add(s, hh, C_ACCENT);
        }
        if (!strncmp(q, "/clear", 6)) {
            s->hist.n = 0;
            ui_hist_add(s, "AI> 已清空对话", C_TEXT);
        } else if (!strncmp(q, "/model", 6)) {
            const char *arg = q + 6;
            while (*arg == ' ') arg++;
            if (!strncmp(arg, "add", 3) && (arg[3] == 0 || arg[3] == ' '))
                cmd_model_add(s, arg + 3);
            else if (*arg) cmd_model_select(s, fb, tx, have_font, arg);
            else {
                static char (*paths)[420] = NULL;
                if (!paths) paths = malloc(64 * 420);
                int n = paths ? collect_models(paths, 64) : 0;
                if (!n) ui_hist_add(s, "AI> 没找到 *.gguf（/models 或 /var/agent/models）", C_WARN);
                for (int i = 0; i < n; i++) {
                    char line[300];
                    const char *b = strrchr(paths[i], '/'); b = b ? b + 1 : paths[i];
                    snprintf(line, sizeof(line), "AI> %d) %s (%.0f MB)%s", i + 1, b,
                             file_mb(paths[i]),
                             strcmp(paths[i], g_model_cur) ? "" : "  <- 当前");
                    ui_hist_add(s, line, C_TEXT);
                }
                if (n) ui_hist_add(s, "AI> 切换：/model <编号>", C_TEXT);
            }
        } else if (!strncmp(q, "/git", 4)) {
            const char *a = q + 4;
            while (*a == ' ') a++;
            char path[520] = "", line[600];
            if (!a[0]) ui_hist_add(s, "AI> 用法：/git owner/repo 或 /git https://github.com/owner/repo", C_WARN);
            else if (apps_git(a, path, sizeof(path)) == 0) {
                snprintf(line, sizeof(line), "AI> 源码已拉到 %s（/apps 可看清单）", path);
                ui_hist_add(s, line, C_TEXT);
            } else ui_hist_add(s, "AI> 拉取失败，看串口里 apps: 开头的行", C_WARN);
        } else if (!strncmp(q, "/gh", 3)) {
            const char *a = q + 3;
            while (*a == ' ') a++;
            if (!a[0]) { ui_hist_add(s, "AI> 用法：/gh owner/repo [资产名片段]", C_WARN); }
            else {
                char spec[256], hint[128] = "", path[520] = "", line[600];
                snprintf(spec, sizeof(spec), "%s", a);
                char *sp = strchr(spec, ' ');
                if (sp) { *sp = 0; snprintf(hint, sizeof(hint), "%s", sp + 1); }
                if (apps_gh(spec, hint[0] ? hint : NULL, path, sizeof(path)) == 0) {
                    snprintf(line, sizeof(line), "AI> 已安装 %s → %s", spec, path);
                    ui_hist_add(s, line, C_TEXT);
                } else ui_hist_add(s, "AI> 下载/安装失败，看串口里 apps: 开头的行", C_WARN);
            }
        } else if (!strncmp(q, "/sh", 3)) {
            const char *a = q + 3;
            while (*a == ' ') a++;
            if (!*a) ui_hist_add(s, "AI> 用法：/sh <shell 命令>（cat/sed/echo/grep 都在；https 请用 /opt/agentos/bin/curl，guest 的 wget 不校验证书）", C_WARN);
            else {
                /* 第六十四轮：改用 tool_sh（fork+exec+超时+输出上限），不再 popen：
                 * popen 在 PID1 里跑等于把 SIGCHLD 回收和 stdio 都搅在一起，也没有超时，
                 * 一条 `ping` 或 `sleep` 就能把整块屏幕钉死。 */
                extern tool_result_t *tool_sh(const char *cmd, char *out, size_t cap, long timeout_ms);
                static char out[6000];
                static char keep[5001];
                /* 第七十九轮：20 s 写死太短 —— 在 guest 里 `go build`、装包、解压大文件
                 * 都会被这条"安全超时"砍断，而且砍断后只剩一句"超时被杀"，用户以为命令错了。
                 * 改成 AGO_SH_TIMEOUT（默认 60 s，允许 1 s～10 min），并在日志里带上预算。 */
                long sh_to = 60000;
                { const char *e = getenv("AGO_SH_TIMEOUT"); if (e) sh_to = atol(e); }
                if (sh_to < 1000) sh_to = 1000;
                if (sh_to > 600000) sh_to = 600000;
                tool_result_t *rr = tool_sh(a, out, sizeof(out), sh_to);
                size_t got = rr->bytes;
                logline("sh: 执行 %.120s → %zu 字节 rc=%d %ldms (timeout=%ldms)%s", a, got, rr->rc,
                        rr->ms, sh_to, rr->rc == -2 ? " (超时被杀)" : "");
                if (got) {   /* 输出也落串口：UI 只在屏幕上，远端点不了只能猜 */
                    size_t k = 0;
                    for (size_t i = 0; i < got && k < sizeof(keep) - 1; i++) {
                        char c = out[i];
                        if (c == '\n') { keep[k++] = '|'; continue; }
                        if (c < 32) continue;
                        keep[k++] = c;
                    }
                    keep[k] = 0;
                    logline("sh: 输出 %s", keep);
                }
                if (!got) ui_hist_add(s, "AI> （无输出）", C_DIM);
                else {
                    /* E303：旧版 /sh 把输出硬截成前 10 行，`ps`、`ls -l`、日志一类的
                     * 真实命令超过 10 行就永远看不到后半段。历史本身已经支持
                     * PgUp/PgDn 翻页，这里改为保留最后 120 行；超过 120 行时在
                     * 末尾提示总行数，并建议用 head/tail/grep 进一步缩小。 */
                    int total = 0;
                    for (size_t i = 0; i < got; i++) if (out[i] == '\n') total++;
                    if (got && out[got - 1] != '\n') total++;
                    int max_show = 120;
                    int skip = total > max_show ? total - max_show : 0;
                    int shown = 0;
                    char *ln = out;
                    while (ln && *ln) {
                        char *nl = strchr(ln, '\n');
                        if (nl) *nl = 0;
                        if (skip > 0) skip--;
                        else if (shown < max_show) {
                            /* E304：E303 只按输出行数保留，单行仍用 %.240s 硬截断。
                             * `curl` 返回一行 JSON、`ls -l` 长路径、日志单行超过 240 字节
                             * 时会丢行尾；历史每条 text 有 1024 字节，按 UTF-8 边界把
                             * 长行分成多条 AI>（每段最多 240 字节），PgUp/PgDn 可看全。 */
                            const char *p = ln;
                            size_t remain = strlen(p);
                            while (remain > 0) {
                                size_t take = remain > 240 ? 240 : remain;
                                if (take < remain) {
                                    while (take > 0 && ((unsigned char)p[take] & 0xC0) == 0x80) take--;
                                    if (take == 0) take = 1;   /* 非法 UTF-8 也不死循环 */
                                }
                                char chunk[256];
                                memcpy(chunk, p, take);
                                chunk[take] = 0;
                                char line[300];
                                snprintf(line, sizeof(line), "AI> %s", chunk);
                                ui_hist_add(s, line, C_TEXT);
                                p += take;
                                remain -= take;
                            }
                            shown++;
                        }
                        ln = nl ? nl + 1 : NULL;
                    }
                    if (total > shown) {
                        char note[180];
                        snprintf(note, sizeof(note),
                                 "AI> …（共 %d 行，只显示最后 %d 行；完整内容请用 head/tail/grep 缩小）",
                                 total, shown);
                        ui_hist_add(s, note, C_DIM);
                    }
                    if (rr->truncated)
                        ui_hist_add(s, "AI> …（输出超过 6000 字节，已截断；完整内容请重定向到文件再读）", C_DIM);
                }
            }
        } else if (!strncmp(q, "/memory", 7)) {
            static char out[8000];
            mem_list(out, sizeof(out), 12);
            char *ln = out;
            while (ln && *ln) {
                char *nl = strchr(ln, '\n');
                if (nl) *nl = 0;
                ui_hist_add(s, ln, C_TEXT);
                ln = nl ? nl + 1 : NULL;
            }
        } else if (!strncmp(q, "/recall", 7)) {
            const char *a = q + 7;
            while (*a == ' ') a++;
            static char out[8000];
            mem_search(a, out, sizeof(out));
            char *ln = out;
            while (ln && *ln) {
                char *nl = strchr(ln, '\n');
                if (nl) *nl = 0;
                ui_hist_add(s, ln, C_TEXT);
                ln = nl ? nl + 1 : NULL;
            }
        } else if (!strncmp(q, "/mcp", 4)) {
            const char *a = q + 4;
            while (*a == ' ') a++;
            static char buf[4096];
            if (!strncmp(a, "add-http", 8)) {
                char nm[64] = "", url[512] = "", token[512] = "";
                int n = sscanf(a + 8, " %63s %511s %511s", nm, url, token);
                if (n < 2) ui_hist_add(s, "AI> 用法：/mcp add-http 名字 URL [token]（Streamable HTTP）", C_WARN);
                else {
                    int rc = mcp_add_http(nm, url, n >= 3 ? token : NULL);
                    char line[200];
                    snprintf(line, sizeof(line), "AI> %s HTTP MCP：%s", rc == 0 ? "已添加" : "添加失败", nm);
                    ui_hist_add(s, line, rc == 0 ? C_TEXT : C_WARN);
                }
            } else if (!strncmp(a, "add-zenlayer", 12)) {
                char nm[64] = "", tenant[128] = "", provider[64] = "", token[512] = "";
                int n = sscanf(a + 12, " %63s %127s %63s %511s", nm, tenant, provider, token);
                if (n < 3) ui_hist_add(s, "AI> 用法：/mcp add-zenlayer 名字 租户ID 提供方 [key]（拼 https://mcp.ecn.ai/租户ID/提供方/mcp；不填 key 走匿名）", C_WARN);
                else {
                    int rc = mcp_add_zenlayer(nm, tenant, provider, n >= 4 ? token : NULL);
                    char line[300];
                    snprintf(line, sizeof(line), "AI> %s Zenlayer MCPG：%s（%s/%s，%s）", rc == 0 ? "已添加" : "添加失败", nm, tenant, provider, n >= 4 ? "带 key" : "匿名");
                    ui_hist_add(s, line, rc == 0 ? C_TEXT : C_WARN);
                }
            } else if (!strncmp(a, "add", 3)) {
                char nm[64], cmdline[400] = "";
                sscanf(a + 3, " %63s %399[^\n]", nm, cmdline);
                if (nm[0] && cmdline[0]) {
                    int rc = mcp_add(nm, cmdline);
                    ui_hist_add(s, rc == 0 ? "AI> 已添加 MCP 服务端" : "AI> 添加失败（配置写不了）",
                                rc == 0 ? C_TEXT : C_WARN);
                } else ui_hist_add(s, "AI> 用法：/mcp add 名字 <服务端命令>；远程用 /mcp add-http 名字 URL token", C_WARN);
            } else if (!strncmp(a, "tools", 5)) {
                char nm[64] = "", tools[2048] = "";
                sscanf(a + 5, " %63s", nm);
                int n = mcp_tools(nm, tools, sizeof(tools));
                char line[2600];
                if (n < 0) snprintf(line, sizeof(line), "AI> 连不上 %s（看串口 mcp: 日志）", nm);
                else snprintf(line, sizeof(line), "AI> %s 提供 %d 个工具：%s", nm, n, tools);
                ui_hist_add(s, line, n < 0 ? C_WARN : C_TEXT);
            } else if (!strncmp(a, "call", 4)) {
                char nm[64] = "", tool[96] = "", args[400] = "{}";
                sscanf(a + 4, " %63s %95s %399[^\n]", nm, tool, args);
                static char res[4096];
                int rc = mcp_call(nm, tool, args, res, sizeof(res));
                ui_hist_add(s, rc == 0 ? res : "AI> 调用失败（看串口 mcp: 日志）", rc == 0 ? C_TEXT : C_WARN);
            } else {
                mcp_list(buf, sizeof(buf));
                char *ln = buf;
                while (ln && *ln) {
                    char *nl = strchr(ln, '\n');
                    if (nl) *nl = 0;
                    ui_hist_add(s, ln, C_TEXT);
                    ln = nl ? nl + 1 : NULL;
                }
            }
        } else if (!strncmp(q, "/cdp", 4)) {
            const char *a = q + 4;
            while (*a == ' ') a++;
            static char buf[8192];
            if (!strncmp(a, "shot", 4)) {
                int rc = cdp_shot(buf, sizeof(buf));
                ui_hist_add(s, buf, rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "eval", 4)) {
                const char *e2 = a + 4;
                while (*e2 == ' ') e2++;
                int rc = e2[0] ? cdp_eval(e2, buf, sizeof(buf)) : -1;
                ui_hist_add(s, rc == 0 ? buf : (e2[0] ? buf : "AI> 用法：/cdp eval <JS 表达式>"),
                            rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "type", 4)) {
                const char *t = a + 4;
                while (*t == ' ') t++;
                int rc = t[0] ? cdp_type(t, buf, sizeof(buf)) : -1;
                ui_hist_add(s, rc == 0 ? buf : (t[0] ? buf : "AI> 用法：/cdp type <要输入的文字>"),
                            rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "key", 3)) {
                char kname[32] = "";
                sscanf(a + 3, " %31s", kname);
                int rc = kname[0] ? cdp_key(kname, buf, sizeof(buf)) : -1;
                ui_hist_add(s, rc == 0 ? buf : (kname[0] ? buf : "AI> 用法：/cdp key enter|tab|esc|backspace|space|delete|up|down|left|right"),
                            rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "click", 5)) {
                int cx = -1, cy = -1;
                sscanf(a + 5, " %d %d", &cx, &cy);
                int rc = (cx >= 0 && cy >= 0) ? cdp_click(cx, cy, buf, sizeof(buf)) : -1;
                ui_hist_add(s, rc == 0 ? buf : (cx >= 0 ? buf : "AI> 用法：/cdp click <x> <y>"),
                            rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "do", 2) && (a[2] == ' ' || a[2] == 0)) {
                const char *sc = a + 2;
                while (*sc == ' ') sc++;
                int rc = sc[0] ? cdp_batch(sc, buf, sizeof(buf)) : -1;
                ui_hist_add(s, rc == 0 ? buf : (sc[0] ? buf : "AI> 用法：/cdp do click:100 200;type:hello;key:enter;eval:document.title"),
                            rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "open", 4)) {
                const char *u = a + 4;
                while (*u == ' ') u++;
                int rc = u[0] ? cdp_open(u, buf, sizeof(buf)) : -1;
                ui_hist_add(s, rc == 0 ? buf : "AI> 打不开（先起 chromium --remote-debugging-port=9222）",
                            rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "close", 5)) {
                char id[128] = "";
                sscanf(a + 5, " %127s", id);
                int rc = cdp_close(id);
                ui_hist_add(s, rc == 0 ? "AI> 已关闭该标签" : "AI> 关闭失败", rc == 0 ? C_TEXT : C_WARN);
            } else if (!strncmp(a, "port", 4)) {
                int p = atoi(a + 4);
                cdp_set_port(p);
                char l[100];
                snprintf(l, sizeof(l), "AI> CDP 端口 = %d", p > 0 ? p : 9222);
                ui_hist_add(s, l, C_TEXT);
            } else {
                int alive = cdp_alive();
                int rc = alive ? cdp_targets(buf, sizeof(buf)) : -1;
                if (rc != 0) ui_hist_add(s, "AI> 没有可连的浏览器（Chromium 需带 --remote-debugging-port=9222）", C_WARN);
                else ui_hist_add(s, buf[0] ? buf : "AI> 浏览器在线，但没有打开的标签", C_TEXT);
            }
        } else if (!strncmp(q, "/timer", 6) || !strncmp(q, "/every", 6)) {
            int every = !strncmp(q, "/every", 6);
            const char *a = q + (every ? 6 : 6);
            while (*a == ' ') a++;
            char dur[32] = "", prompt[400] = "";
            sscanf(a, "%31s %399[^\n]", dur, prompt);
            long secs = parse_dur(dur);
            if (secs < 0) {
                ui_hist_add(s, "AI> 用法：/timer 30s [提示] 或 /every 1h 提示", C_WARN);
            } else {
                if (!prompt[0]) snprintf(prompt, sizeof(prompt), "定时唤醒：汇报一次当前状态");
                int rc = every ? sched_add_every(secs, prompt) : sched_add_once(secs, prompt);
                char line[400];
                snprintf(line, sizeof(line), rc == 0 ? "AI> 已设定 %s %ld 秒后首次触发：%.60s" : "AI> 设定失败",
                         every ? "周期任务每" : "倒计时", secs, prompt);
                ui_hist_add(s, line, rc == 0 ? C_TEXT : C_WARN);
            }
        } else if (!strncmp(q, "/sched", 6)) {
            const char *a = q + 6;
            while (*a == ' ') a++;
            static char buf[2048];
            if (!strncmp(a, "del", 3)) {
                int idx = atoi(a + 3);
                int rc = sched_del(idx);
                ui_hist_add(s, rc == 0 ? "AI> 已删除该任务" : "AI> 编号不存在", rc == 0 ? C_TEXT : C_WARN);
            } else {
                sched_list(buf, sizeof(buf));
                char *ln = buf;
                while (ln && *ln) {
                    char *nl = strchr(ln, '\n');
                    if (nl) *nl = 0;
                    ui_hist_add(s, ln, C_TEXT);
                    ln = nl ? nl + 1 : NULL;
                }
            }
        } else if (!strncmp(q, "/version", 8)) {
            char v[160], line[400];
            ago_version(v, sizeof(v));
            struct utsname un; uname(&un);
            snprintf(line, sizeof(line), "AI> AgentOS %s  %s  kernel %s", v, un.machine, un.release);
            ui_hist_add(s, line, C_TEXT); logline("version: %s", line);
            snprintf(line, sizeof(line), "AI> 模型 %s  后端 %s  远端平台 %d 个（当前 %s）",
                     s->model, s->backend, remote_count(), remote_current() ? remote_current() : "本地");
            ui_hist_add(s, line, C_TEXT); logline("version: %s", line);
        } else if (!strncmp(q, "/update", 7)) {
            const char *a = q + 7;
            while (*a == ' ') a++;
            static char buf[2048];
            if (!strncmp(a, "apply", 5)) {
                int rc = update_apply(buf, sizeof(buf));
                ui_hist_add(s, buf, rc == 0 ? C_TEXT : C_WARN);
            } else {
                int rc = update_check(buf, sizeof(buf));
                ui_hist_add(s, buf, rc < 0 ? C_WARN : C_TEXT);
            }
        } else if (!strncmp(q, "/provider", 9)) {
            const char *a = q + 9;
            while (*a == ' ') a++;
            static char buf[4096];
            if (!*a || !strncmp(a, "list", 4)) {
                remote_list(buf, sizeof(buf));
                char *ln = buf;
                while (ln && *ln) {
                    char *nl = strchr(ln, '\n');
                    if (nl) *nl = 0;
                    ui_hist_add(s, ln, C_TEXT);
                    ln = nl ? nl + 1 : NULL;
                }
            } else if (!strncmp(a, "zenlayer", 8)) {
                char model[128] = "", key[512] = "";
                int n = sscanf(a + 8, " %127s %511s", model, key);
                if (n < 2) ui_hist_add(s, "AI> 用法：/provider zenlayer 模型 <key>（固定 base=https://gateway.theturbo.ai/v1）", C_WARN);
                else if (remote_add("zenlayer", "openai", "https://gateway.theturbo.ai/v1", model, key) == 0) {
                    char line[300];
                    snprintf(line, sizeof(line), "AI> 已添加 Zenlayer AIG：%s（/provider use zenlayer 启用）", model);
                    ui_hist_add(s, line, C_TEXT);
                } else ui_hist_add(s, "AI> 添加失败（写配置出错）", C_WARN);
            } else if (!strncmp(a, "add", 3)) {
                char nm[64], kind[16], base[256], model[128], key[512] = "";
                int n = sscanf(a + 3, " %63s %15s %255s %127s %511s", nm, kind, base, model, key);
                if (n < 4) ui_hist_add(s, "AI> 用法：/provider add 名字 openai|anthropic base_url 模型 [key]，或 /provider zenlayer 模型 <key>", C_WARN);
                else if (remote_add(nm, kind, base, model, n >= 5 ? key : NULL) == 0) {
                    char line[300];
                    snprintf(line, sizeof(line), "AI> 已添加 %s（/provider use %s 启用）", nm, nm);
                    ui_hist_add(s, line, C_TEXT);
                } else ui_hist_add(s, "AI> 添加失败（写配置出错）", C_WARN);
            } else if (!strncmp(a, "use", 3)) {
                char nm[64] = "";
                sscanf(a + 3, " %63s", nm);
                if (remote_use(nm) == 0) {
                    char line[300];
                    int unloaded = 0;
                    /* 用户切远端后，本地模型不能继续占着 1.1G 内存（TCG 里更明显）。
                     * 已装好/正在装的引擎都停掉；下次回 local 时 engine_ask 会按需重装。 */
                    if (remote_current() && (g_ep_ready || g_load_busy || g_ep.pid > 1 || g_load.pid > 1)) {
                        if (g_load.pid > 1 && g_load.pid != g_ep.pid) {
                            kill(g_load.pid, SIGTERM);
                            int st = 0; waitpid(g_load.pid, &st, WNOHANG);
                        }
                        engine_stop(&g_ep);
                        g_ep_ready = 0; g_load_busy = 0; g_load.pid = 0;
                        unloaded = 1;
                        logline("remote: 切到 %s，已卸载本地引擎", remote_current());
                    }
                    snprintf(line, sizeof(line), "AI> 后端已切到 %s（已持久化%s）",
                             remote_current() ? remote_current() : "本地引擎",
                             unloaded ? "，本地模型已卸载" : "");
                    ui_hist_add(s, line, C_TEXT);
                } else ui_hist_add(s, "AI> 没有这个平台（/provider 看列表）", C_WARN);
            } else if (!strncmp(a, "test", 4)) {
                char A[2048] = {0};
                if (!remote_current()) ui_hist_add(s, "AI> 当前是本地引擎（先 /provider use <名字>）", C_WARN);
                else {
                    long t0 = (long)ETICK();
                    int n = remote_ask("用一句话介绍一下你自己", 32, A, sizeof(A), 90000);
                    long dt = (long)ETICK() - t0;
                    char line[1200];
                    snprintf(line, sizeof(line), "AI> %s（%d 字节，%.1f s）", n ? A : "(无输出)", n, dt / 1000.0);
                    ui_hist_add(s, line, n ? C_TEXT : C_WARN);
                }
            } else ui_hist_add(s, "AI> 用法：/provider [add|use|test] …", C_WARN);
        } else if (!strncmp(q, "/agent", 6) && (q[6] == ' ' || q[6] == 0)) {
            /* 2026-12-03：agent 的自身命令必须能被主/子 agent 直接 RUN。
             * 这里不是再造一套命令分发，而是给 agent 一个可自省的自命令：
             * 状态、可用自身命令、以及后续由同一 submit_turn 分发执行的能力。 */
            const char *a = q + 6;
            while (*a == ' ') a++;
            char model[128] = "-";
            first_model(model, sizeof(model));
            if (strrchr(model, '/')) memmove(model, strrchr(model, '/') + 1, strlen(strrchr(model, '/')) + 1);
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN); if (ncpu < 1) ncpu = 1;
            char line[900];
            if (!*a || !strcmp(a, "status")) {
                snprintf(line, sizeof(line),
                         "AgentOS agent：PID1，模型 %s，后端 %s，线程 %ld，历史 %d 行，运行任务 %d，引擎 %s。"
                         "自身命令：/help /version /model /agent /sh /skill /tasks /apps /provider "
                         "/devices /kbd /clip /memory /recall /cdp /mcp /bench /git /gh /pull /update "
                         "/timer /every /sched /clear",
                         model, s->backend[0] ? s->backend : "-", ncpu, s->hist.n,
                         task_running(), g_ep_ready ? "ready" : "未启动");
                ui_hist_add(s, line, C_TEXT);
            } else if (!strcmp(a, "commands")) {
                ui_hist_add(s, "AI> 自身命令（都可被 agent RUN）：/help /version /model /agent /sh /skill "
                               "/tasks /apps /provider /devices /kbd /clip /memory /recall /cdp /mcp /bench "
                               "/git /gh /pull /update /timer /every /sched /clear", C_TEXT);
            } else {
                ui_hist_add(s, "AI> 用法：/agent status | /agent commands", C_WARN);
            }
        } else if (!strncmp(q, "/apps", 5)) {
            static char buf[4096];
            int n = apps_list(buf, sizeof(buf));
            if (n) {
                char *ln = buf;
                while (ln && *ln) {
                    char *nl = strchr(ln, '\n');
                    if (nl) *nl = 0;
                    ui_hist_add(s, ln, C_TEXT);
                    ln = nl ? nl + 1 : NULL;
                }
            } else ui_hist_add(s, "AI> 还没装任何应用（/git 拉源码，/gh 装 release）", C_WARN);
        } else if (!strncmp(q, "/skill", 6)) {
            /* 第九十五轮：应用即技能。所有命令（内置斜杠命令、/opt/agentos/bin、
             * /var/agent/apps/bin）都进同一张清单；首次用到没有说明的命令时，
             * 用 --help 探到结果写成 /var/agent/skills/<name>.md，agent 下次直接读。 */
            const char *a = q + 6;
            while (*a == ' ') a++;
            static char buf[8192];
            if (!*a || !strncmp(a, "list", 4)) {
                skills_list(buf, sizeof(buf));
                char *ln = buf;
                while (ln && *ln) {
                    char *nl = strchr(ln, '\n');
                    if (nl) *nl = 0;
                    if (*ln) ui_hist_add(s, ln, C_TEXT);
                    ln = nl ? nl + 1 : NULL;
                }
            } else if (!strncmp(a, "show", 4)) {
                char nm[128] = "";
                sscanf(a + 4, " %127s", nm);
                if (!nm[0]) ui_hist_add(s, "AI> 用法：/skill show <命令名>", C_WARN);
                else {
                    char probe[600] = "";
                    /* 内置 agentos 的正文是随 payload 的 .md；第一次 show 时先 seed，
                     * 否则用户看到的是“还没有 skill”，而不是命令总览。 */
                    int erc = skills_ensure(nm, probe, sizeof(probe));
                    int src = erc == 0 ? skills_show(nm, buf, sizeof(buf)) : -1;
                    logline("skill: show %s ensure=%d(%s) show=%d bytes=%zu",
                            nm, erc, probe, src, src == 0 ? strlen(buf) : 0);
                    if (src == 0) {
                        char *ln = buf;
                        while (ln && *ln) {
                            char *nl = strchr(ln, '\n');
                            if (nl) *nl = 0;
                            ui_hist_add(s, ln, C_TEXT);
                            ln = nl ? nl + 1 : NULL;
                        }
                    } else ui_hist_add(s, probe[0] ? probe : buf, C_WARN);
                }
            } else if (!strncmp(a, "probe", 5)) {
                char nm[128] = "";
                sscanf(a + 5, " %127s", nm);
                if (!nm[0]) ui_hist_add(s, "AI> 用法：/skill probe <命令名|路径>", C_WARN);
                else {
                    int rc = skills_probe(nm, buf, sizeof(buf));
                    char line[420];
                    snprintf(line, sizeof(line), "AI> %s", buf);
                    ui_hist_add(s, line, rc == 0 ? C_TEXT : C_WARN);
                }
            } else if (!strncmp(a, "catalog", 3)) {
                skills_catalog(buf, sizeof(buf));
                char line[1100];
                snprintf(line, sizeof(line), "AI> %s", buf);
                ui_hist_add(s, line, C_TEXT);
            } else ui_hist_add(s, "AI> 用法：/skill [list|show <名字>|probe <名字|路径>|catalog]", C_WARN);
        } else if (!strncmp(q, "/tasks", 6)) {
            char buf[2048];
            int n = task_list(buf, sizeof(buf));
            if (task_count() == 0) n += task_dump_prev(buf + n, sizeof(buf) - n);   /* 只有内存里没任务（刚重启）才显示上轮快照，否则会与实时列表重复 */
            char *ln = buf;
            while (ln && *ln) {
                char *nl = strchr(ln, '\n');
                if (nl) *nl = 0;
                ui_hist_add(s, ln, C_TEXT);
                ln = nl ? nl + 1 : NULL;
            }
            (void)n;
        } else if (!strncmp(q, "/task ", 6) || !strcmp(q, "/task")) {
            const char *p = q + 5;
            while (*p == ' ') p++;
            /* 第六十三轮：/task stop tN、/task retry tN */
            if (!strncmp(p, "stop ", 5)) {
                const char *np = p + 5; while (*np == ' ' || *np == 't') np++;   /* "stop t1" / "stop 1" 都认 */
                int id = atoi(np);
                int rc = task_stop(id, s);
                char line[240];
                if (rc == 0) snprintf(line, sizeof(line), "AI> 已请求取消 t%d", id);
                else if (rc == -1) snprintf(line, sizeof(line), "AI> 没有 t%d 这个任务（/tasks 看列表）", id);
                else if (rc == -2) snprintf(line, sizeof(line), "AI> t%d 已经结束了，不用取消", id);
                else snprintf(line, sizeof(line), "AI> t%d 取消失败 rc=%d", id, rc);
                if (rc != 0) ui_hist_add(s, line, C_WARN);
                else { /* task_stop 自己已经贴了一行进度，这里只补一句确认 */ ui_hist_add(s, line, C_TEXT); }
            } else if (!strncmp(p, "retry ", 6)) {
                const char *np = p + 6; while (*np == ' ' || *np == 't') np++;
                int id = atoi(np);
                if (!g_ep_ready && remote_current()) { g_ep_ready = 1; logline("/task 使用远端 provider，跳过本地引擎"); }
                if (!g_ep_ready) {
                    char model[320];
                    if (first_model(model, sizeof(model))) {
                        long ncpu = sysconf(_SC_NPROCESSORS_ONLN); if (ncpu < 1) ncpu = 1; if (ncpu > 8) ncpu = 8;
                        if (engine_start(&g_ep, model, (int)ncpu, 120000) == 0) g_ep_ready = 1;
                    }
                }
                int nid = task_retry(id, s);
                char line[240];
                if (nid > 0) snprintf(line, sizeof(line), "AI> t%d 已重起为 t%d（在跑 %d 个）", id, nid, task_running());
                else if (nid == -4) snprintf(line, sizeof(line), "AI> t%d 还在跑，先 /task stop %d", id, id);
                else snprintf(line, sizeof(line), "AI> 重试失败 rc=%d", nid);
                if (nid != -1) ui_hist_add(s, line, nid > 0 ? C_ACCENT : C_WARN);
            } else
            if (!*p) ui_hist_add(s, "AI> 用法：/task <一句话任务>  或  /task !<命令> -- <问题>（子 agent 会真的跑命令再答，见 /tasks 的工具次数）", C_WARN);
            else {
                char model[320];
                long ncpu = sysconf(_SC_NPROCESSORS_ONLN); if (ncpu < 1) ncpu = 1; if (ncpu > 8) ncpu = 8;
                int threads = (int)ncpu;
                long wait = 240000;
                const char *wms = getenv("AGO_ASK_WAIT"); if (wms) wait = atol(wms);
                if (!first_model(model, sizeof(model))) ui_hist_add(s, "AI> 缺模型，先 /pull", C_WARN);
                else {
                    /* 子 agent 只连已就绪的引擎；没起过就先起一次，避免多个子进程同时抢端口 */
                    if (!g_ep_ready && remote_current()) { g_ep_ready = 1; logline("/task 使用远端 provider，跳过本地引擎"); }
                    if (!g_ep_ready) {
                        if (engine_start(&g_ep, model, threads, 120000) == 0) g_ep_ready = 1;
                        else logline("/task 引擎起不来 status=%d", engine_reap(&g_ep));
                    }
                    int id = task_spawn(p, model, threads, wait);
                    char line[240];
                    if (id > 0) {
                        if (task_state_of(id) == TASK_ST_QUEUED)
                            snprintf(line, sizeof(line), "AI> t%d 已排队（在跑 %d/%d，槽位空出会自动开工；/task stop %d 可撤）",
                                     id, task_running(), task_max_par(), id);
                        else
                            snprintf(line, sizeof(line), "AI> 已起子任务 t%d（在跑 %d/%d），完成后自动贴回 /tasks 查看",
                                     id, task_running(), task_max_par());
                        ui_hist_add(s, line, C_ACCENT);
                    } else {
                        snprintf(line, sizeof(line), "AI> 子任务起不来 rc=%d", id);
                        ui_hist_add(s, line, C_WARN);
                    }
                }
            }
        } else if (!strncmp(q, "/kbd", 4)) {
            const char *a = q + 4;
            while (*a == ' ') a++;
            char line[240];
            if (!*a || !strcmp(a, "show")) {
                snprintf(line, sizeof(line), "AI> 键盘布局 %s（可用 us / de / fr；/kbd de 直接切换并写进 DATA 分区）",
                         input_layout_get());
                ui_hist_add(s, line, C_TEXT);
            } else if (input_layout_set(a)) {
                char l2[240];
                snprintf(l2, sizeof(l2), "AI> 键盘布局已切到 %s", input_layout_get());
                ui_hist_add(s, l2, C_ACCENT);
                logline("kbd 布局切换 -> %s", input_layout_get());
                /* 持久化：写进 DATA 分区（/var/agent），下次开机 kb_layout_boot 读它 */
                /* 第六十九轮教训：只 fclose 不 fsync，掉电会留下"文件在、内容空"，
                 * 下次开机读成空布局退回 us。这里也补 fsync。 */
                int kfd = open("/var/agent/kbd-layout", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (kfd >= 0) {
                    char kl2[24];
                    int ln2 = snprintf(kl2, sizeof(kl2), "%s\n", input_layout_get());
                    int wr2 = (int)write(kfd, kl2, (size_t)ln2);
                    fsync(kfd); close(kfd); sync();
                    logline("kbd 布局已写进 /var/agent/kbd-layout（%d B）", wr2);
                } else logline("kbd 布局没能写进 /var/agent/kbd-layout（DATA 分区只读或没挂）");
            } else {
                snprintf(line, sizeof(line), "AI> 不认识的布局 \"%s\"（可用 us / de / fr）", a);
                ui_hist_add(s, line, C_WARN);
            }
        } else if (!strncmp(q, "/clip", 5)) {
            char line[240];
            if (!g_clip_len) {
                ui_hist_add(s, "AI> 剪贴板是空的（Ctrl+C 复制输入行/历史末行，Ctrl+X 剪切，Ctrl+V 粘贴）", C_TEXT);
            } else {
                char prev[64];
                int n = g_clip_len < 48 ? g_clip_len : 48;
                memcpy(prev, g_clip, (size_t)n); prev[n] = 0;
                for (int i = 0; i < n; i++) if (prev[i] == '\n') prev[i] = ' ';
                snprintf(line, sizeof(line), "AI> 剪贴板 %d 字节：%.48s%s", g_clip_len, prev,
                         g_clip_len > 48 ? "…" : "");
                ui_hist_add(s, line, C_ACCENT);
            }
        } else if (!strncmp(q, "/devices", 8)) {
            cmd_devices(s);
        } else if (!strncmp(q, "/pull", 5)) {
            const char *u = q + 5;
            while (*u == ' ') u++;
            cmd_pull(s, u, "/var/agent/models");
        } else if (!strncmp(q, "/bench", 6)) {
            char model[320], A[256] = {0};
            if (!first_model(model, sizeof(model))) ui_hist_add(s, "AI> 缺模型，先 /pull", C_WARN);
            else {
                long t0 = (long)ETICK();
                engine_ask(&g_ep, model, "用一句话介绍你自己", 32, 4, A, sizeof(A), 240000);
                long dt = (long)ETICK() - t0;
                char line[240];
                snprintf(line, sizeof(line), "AI> %d token / %.1f s = %.1f tok/s", 32, dt / 1000.0, 32 * 1000.0 / (double)(dt ? dt : 1));
                ui_hist_add(s, line, C_TEXT);
                logline("bench dt=%ldms", dt);
            }
        } else {
            ui_hist_add(s, "AI> 可用命令：/help  /model [/n|add [来源] [编号]]  /agent [status|commands]  /pull <url>  /git <repo>  /gh <repo> [资产]  /apps  /skill  /provider  /version  /update [/apply]  /timer  /every  /sched  /mcp  /cdp  /sh  /memory  /recall  /devices  /kbd  /clip  /bench  /clear", C_WARN);
        }
        s->busy = 0;
        ui_set_status(s, "就绪");
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    char hdr[300];
    int resuming = g_resume;         /* 第六十七轮：装载完成后自动接着问，别把"你>"再写一遍 */
    g_resume = 0;
    if (!resuming) {
        snprintf(hdr, sizeof(hdr), "你> %s", q);
        ui_hist_add(s, hdr, C_ACCENT);
    }
    s->input[0] = 0;
    s->icur = 0;
    s->pinyin[0] = 0;
    s->ncand = 0;
    s->busy = 1;
    g_mt.active = 0;                  /* 新一轮：清掉上一轮可能残留的工具上下文 */
    ui_set_status(s, "推理中…");
    if (have_font) ui_render(fb, tx, s);

    char model[320];
    const char *rmodel = remote_model();
    if (rmodel && *rmodel) snprintf(model, sizeof(model), "%s", rmodel);
    if (!rmodel && !first_model(model, sizeof(model))) {
        /* 缺模型不该只留一句"放一个 gguf 就行"：/models 里的东西在 squashfs 里，
         * 只有 switch_root 成功（磁盘系统或介质 p2 挂上）才看得见。把这两种情况分开报，
         * 用户才能一眼看出是"没装系统"还是"真没模型"（本轮用户报的就是这个现象）。 */
        {
            char why[300];
            if (!getenv("AGO_SWITCHED_ROOT"))
                snprintf(why, sizeof(why), "（当前跑在 initramfs：磁盘上没有系统、介质也没挂上，"
                         "/models 不可见 —— 先从菜单选安装，或用同一张盘 live 启动）");
            else if (access("/models", F_OK) != 0)
                snprintf(why, sizeof(why), "（/models 不存在：系统盘结构异常）");
            else
                snprintf(why, sizeof(why), "（/models 是空的：把 *.gguf 放进 /var/agent/models 或 /models）");
            char m[600];
            snprintf(m, sizeof(m), "AI> 未找到 GGUF 模型%s", why);
            ui_hist_add(s, m, C_WARN);
        }
        s->busy = 0; ui_set_status(s, "缺模型");
        if (have_font) ui_render(fb, tx, s);
        return;
    }

    logline("submit_turn enter model=%s", model);
    /* 历史对话 + 长期记忆作为 provider 上下文；本地引擎不使用，避免 TCG 上 prefill 爆炸。 */
    chat_ctx_build(q);
    engine_set_context(g_req_ctx);
    /* 远端 provider 已启用时不要为了“本地兜底”先把 1.1G 模型装进 TCG：
     * engine_ask 的 remote 分支直接发 HTTP，本地引擎只会在远端失败时才需要。
     * 把 g_ep_ready 置 1 只是跳过本段本地装载，engine_ask 仍会在真正回退时自己拉起。 */
    if (remote_current()) {
        g_ep_ready = 1;
        logline("submit_turn 使用远端 provider=%s，跳过本地引擎装载", remote_current());
    }
    engine_set_logger(eng_log_bridge);   /* 引擎日志并进串口，真机上唯一可见窗口 */
    long wait_ms = 120000;
    const char *w = getenv("AGO_ENGINE_WAIT");
    if (w) wait_ms = atol(w);
    /* 第七十七轮：AGO_ASK_WAIT 在交互路径上曾经形同虚设 —— 问答预算直接借用了
     * AGO_ENGINE_WAIT（端口等待）。1.5B 在 TCG 里装载要几分钟，20 s 一到就报
     * "503 轮询结束"。两者本来就该分开：wait=端口/装载，ask=等答复（含装载期轮询）。 */
    long ask_ms = 240000;
    const char *aw = getenv("AGO_ASK_WAIT");
    if (aw) ask_ms = atol(aw);
    /* 线程数按真实核数走：真机上 4 线程硬编码在 2 核机器上就是自伤 */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 8) ncpu = 8;   /* 0.5B 模型用不到更多线程，超过只会抢核 */
    int threads = (int)ncpu;
    /* 第六十七轮：交互式路径下装载也搬出主线程 —— 只 fork 不等待，主循环每轮 poll。
     * 串口/CI 回放与 AGO_ASK_SYNC=1 仍旧整段阻塞，脚本行为不变。 */
    int use_async = have_font && !getenv("AGO_ASK_SYNC");
    /* 第一百零四轮：GUI 是"人看着屏幕等"，不能沿用脚本的 240 s 总时限。
     * TCG 上 1.5B 首轮 prompt eval 实测 287,780 ms，240 s 到点只收到 SSE
     * 保活字节，界面落成"引擎无输出"；而脚本 AGO_CMD 同步路径可以用
     * AGO_ASK_WAIT=600000 明确给预算。交互路径没有这个环境变量时改为
     * 不设总时限，Ctrl+C 随时可中断；显式设置 AGO_ASK_WAIT 仍按用户值封顶。 */
    if (!aw && use_async) ask_ms = 0;
    logline("engine_start 调用（wait=%ld ms, ask=%ld ms%s, threads=%d）",
            wait_ms, ask_ms, ask_ms == 0 ? "（交互式不设总时限，Ctrl+C 可断）" : "", threads);
    if (!g_ep_ready && use_async && g_load_busy) {
        /* 第八十六轮：开机预热正在装（g_load_busy=1）时用户就问了。
         * 不能在这里再 engine_load_begin —— 预热那个进程是我们自己 fork 的，
         * 端口还没绑上时 begin 会走 load_spawn→kill_stale_engine 把它杀掉重装，
         * 白丢已装好的权重。只把问题挂起来，装完由 load_poll_ui 接着问。 */
        snprintf(g_pend_q, sizeof(g_pend_q), "%s", q);
        s->busy = 1;
        ui_set_status(s, "预热装载中…（装完自动接着问）");
        logline("预热装载中，问题排队：\"%.60s\"", q);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    if (!g_ep_ready && use_async) {
        if (engine_load_begin(&g_load, model, threads, wait_ms) != 0) {
            ui_hist_add(s, "AI> 装载子进程起不来（看串口 engine 行）", C_WARN);
            s->busy = 0; ui_set_status(s, "引擎失败");
            if (have_font) ui_render(fb, tx, s);
            return;
        }
        if (!engine_load_poll(&g_load)) {           /* 还没装完：把问题存起来，装完自动接着问 */
            snprintf(g_pend_q, sizeof(g_pend_q), "%s", q);
            g_ep.pid = g_load.pid;                    /* pid 先记上，取消/取证都用它 */
            g_load_busy = 1;
            ui_set_status(s, "装载引擎…（Ctrl+C 取消）");
            logline("装载异步启动 model=%s pid=%d（UI 线程继续收键）", model, (int)g_load.pid);
            if (have_font) ui_render(fb, tx, s);
            return;
        }
        if (g_load.rc == 0) { g_ep.pid = g_load.pid; g_ep_ready = 1; }
        /* 立刻失败（exec 就不成/端口抢不到）就顺着原来的阻塞路径重起一次，
         * 让第五十六轮的"退基线重试"逻辑照旧生效，不在两处写两份 */

    }
    int started = !g_ep_ready ? engine_start(&g_ep, model, threads, wait_ms) : 0;
    if (started == -2) {
        /* 第七十六轮：-2 不是"启动失败"，是"引擎还活着但还没装完"（TCG 里 0.5B 要 140 s）。
         * 这里绝不报错误、也不退基线：挂成异步等待，装完 load_poll_ui 会自动把这句话发出去。 */
        snprintf(g_pend_q, sizeof(g_pend_q), "%s", q);
        g_load_busy = 1;
        if (engine_load_begin(&g_load, model, threads, 240000) == 0
            && !engine_load_poll(&g_load) && g_load.pid > 0) g_ep.pid = g_load.pid;
        s->busy = 1;
        ui_set_status(s, "装载引擎…（引擎仍在装载，装完自动接着问）");
        logline("引擎仍在装载（rc=-2），问题排队等装载完成：\"%.60s\"", q);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    if (started != 0) {
        /* 第五十六轮：这条才是用户真提问的路（自己起引擎，不经过 engine_ask），
         * 原来后端选错/库版本不对时这里只有一句"引擎启动失败"，整机等于不可用。
         * 先退到 CPU 基线再起一次，能起来就继续，起不来才报错。 */
        int first = engine_reap(&g_ep);
        if (backend_fallback_cpu(&g_ep)) {
            logline("引擎 %s 起不来（status=%d）→ 用基线重试", "首次", first);
            g_ep_ready = 0;
            started = engine_start(&g_ep, model, threads, wait_ms);
            if (started == 0) logline("基线重试成功");
            else logline("基线重试仍失败 status=%d（原 status=%d）", engine_reap(&g_ep), first);
        }
    }
    if (started != 0) {
        /* 失败必须上串口：只写进 /tmp/.srv.log 的话，真机上根本看不到 */
        logline("engine start FAILED status=%d（详见 /tmp/.srv.log、/tmp/.exec_err）", engine_reap(&g_ep));
        { FILE *sf = fopen("/tmp/.srv.log", "r");
          if (sf) { char fl[512]; size_t n = fread(fl, 1, sizeof(fl) - 1, sf); fl[n] = 0;
                    for (char *q = fl; *q; q++) if (*q == '\n') *q = ' ';
                    logline("  srv.log: %.400s", fl); fclose(sf); } }
        ui_hist_add(s, "AI> 引擎启动失败（看 /tmp/.srv.log）", C_WARN);
        s->busy = 0; ui_set_status(s, "引擎失败");
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    { static int logged = 0;
      if (!logged) {
        logged = 1;
        const char *pe = getenv("AGO_ENGINE_PORT");
        int pn = pe ? atoi(pe) : 18765;
        logline("engine ready pid=%d port=%d backend=%s", g_ep.pid, pn,
                getenv("GGML_BACKEND_PATH") ? getenv("GGML_BACKEND_PATH") : "-");
        /* 真凭实据：从引擎进程自己的 /proc/<pid>/maps 里读出它实际加载的 libggml-cpu。
         * 光设 GGML_BACKEND_PATH 是没用的 —— payload 的 libggml.so 是 link-time NEEDED
         * 依赖 libggml-cpu.so.1，动态链接器只认 LD_LIBRARY_PATH/RPATH 的目录顺序。 */
        /* 第五十八轮：g_ep.pid 只在"这次自己 fork 的引擎"时有效。后台探测（第五十五轮）
         * 起的引擎被页面复用走 engine_start 的短路分支，pid 就是 0 —— 第五十七轮 arm64
         * 实测这行因此一次都没打出来，"到底载了哪个变体"没有直接证据。
         * pid<=0 时按 /proc 里的 cmdline 反查真正的 llama-server 进程。 */
        int epid = (int)g_ep.pid;
        if (epid <= 0) epid = find_proc_by_cmdline("llama-server");
        if (epid > 0) logline("engine 进程 pid=%d（自 fork 的 pid=%d）", epid, (int)g_ep.pid);
        char mp[64]; snprintf(mp, sizeof(mp), "/proc/%d/maps", epid);
        FILE *mf = epid > 0 ? fopen(mp, "r") : NULL;
        if (mf) { char ln[512], found[300] = "-";
            while (fgets(ln, sizeof(ln), mf)) {
                char *q = strstr(ln, "libggml-cpu.so.1");
                if (q) { char *sp = q; while (sp > ln && sp[-1] != ' ') sp--;
                    char *e = ln + strlen(ln); while (e > ln && (e[-1] == '\n' || e[-1] == ' ')) e--;
                    if (*sp) { snprintf(found, sizeof(found), "%.*s", (int)(e - sp), sp); break; } } }
            fclose(mf);
            logline("engine 实载 libggml-cpu: %s", found);
        }
      } }
    g_ep_ready = 1;

    enum { ACAP = 4096 };
    char *A = calloc(1, ACAP);
    if (!A) { s->busy = 0; return; }
    long t0 = (long)ETICK();
    /* 第六十六轮：交互式路径改成子进程问答（use_async 在上面装载那步就算好，第六十七轮） */
    if (use_async) {
        main_tool_begin(q, model, threads, ask_ms);
        char qbuf[MAIN_TOOL_PROMPT];
        main_tool_prompt(qbuf, sizeof(qbuf));
        int rc = engine_ask_start(&g_ep, model, qbuf, 96, threads, &g_ask, ask_ms);
        logline("ask 异步启动 q=\"%s\" wait=%ldms rc=%d", q, wait_ms, rc);
        free(A);
        if (rc != 0) {
            g_mt.active = 0;
            ui_hist_add(s, "AI> 问答子进程起不来（看串口 engine 行）", C_WARN);
            s->busy = 0; ui_set_status(s, "引擎失败");
            if (have_font) ui_render(fb, tx, s);
            return;
        }
        g_ask_busy = 1;
        ui_set_status(s, "推理中…（Ctrl+C 中断）");
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    /* 同步/串口路径：AGO_ASK_SYNC 下仍然要工作，只是工具执行会阻塞主线程。
     * 与异步路径共用 main_tool_*，保证两条路的 RUN 语义完全一样。 */
    main_tool_begin(q, model, threads, ask_ms);
    for (int round = 0; round < MAIN_TOOL_ROUNDS; round++) {
        char qbuf[MAIN_TOOL_PROMPT];
        main_tool_prompt(qbuf, sizeof(qbuf));
        int n = engine_ask(&g_ep, model, qbuf, 96, 4, A, ACAP, ask_ms);
        logline("ask q=\"%s\" wait=%ldms", q, wait_ms);
        if (n <= 0) break;
        { const char *rr = engine_last_reasoning();
          if (rr && *rr) render_reasoning(s, rr); }
        logline("chat done bytes=%zu text=%.60s", strlen(A), A);
        if (g_mt.round + 1 < MAIN_TOOL_ROUNDS) {
            int ran = main_tool_run(s, A);
            if (ran > 0 && g_mt.final_text[0]) {
                snprintf(A, ACAP, "%s", g_mt.final_text);
                logline("main tool deterministic answer (sync) bytes=%zu", strlen(g_mt.final_text));
                break;
            }
            if (ran > 0) {
                /* 第一百一十轮：同步路径在 submit_turn 里整段阻塞，main_tool_run
                 * 已经把 RUN/工具结果写进历史，但循环里从不 ui_render，用户在整个
                 * 第二轮推理期间只看得到“推理中…”。r110a 在 270,803 ms 已执行
                 * `ls -l /` rc=0 32 ms 并进入 round 1，272 s 截图仍没有 RUN 行。
                 * 工具收口后刷新一次历史与状态，下一轮模型请求再慢慢跑。 */
                ui_set_status(s, "工具已执行，等待终答…（Ctrl+C 中断）");
                if (have_font) ui_render(fb, tx, s);
                logline("main tool sync round %d -> 继续（%d 条）", g_mt.round, ran);
                continue;
            }
        }
        if (g_mt.round + 1 >= MAIN_TOOL_ROUNDS) {
            if (main_tool_answer_wants_run(A)) {
                ui_hist_add(s, "AI> （已到工具轮上限，上面这段未再执行）", C_DIM);
            } else {
                logline("main tool final answer no RUN -> no round-limit warning (sync)");
            }
        }
        break;
    }
    g_mt.active = 0;
    long dt = (long)ETICK() - t0;
    render_answer(s, A);
    chat_ctx_add(q, A);
    free(A);
    backend_note_ready(s);
    s->busy = 0;
    ui_set_status(s, "就绪 - %ld ms", dt);
    if (have_font) ui_render(fb, tx, s);
}

/* ---------- 第九十六轮：内置命令变成可执行工具 ----------
 * 不另写一套 /version、/skill 的实现：submit_turn 的斜杠分支本来就是完整的命令分发，
 * 这里用 ui_capture 临时把 ui_hist_add 的输出接到缓冲区，执行一次原生命令，
 * 再把结果返回给模型。这样新增/修改一个斜杠命令，主对话和子 agent 自动同时获得。
 */
static ui_state_t *g_cmd_ui;

static int agent_internal_exec(ui_state_t *s, const char *cmd, char *out, size_t cap)
{
    if (!s || !cmd || cmd[0] != '/') return -1;
    char save_input[sizeof(s->input)];
    char save_pinyin[sizeof(s->pinyin)];
    char save_status[sizeof(s->status)];
    int save_icur = s->icur, save_ncand = s->ncand, save_sel = s->sel;
    int save_busy = s->busy, save_scroll = s->hist.scroll;
    snprintf(save_input, sizeof(save_input), "%s", s->input);
    snprintf(save_pinyin, sizeof(save_pinyin), "%s", s->pinyin);
    snprintf(save_status, sizeof(save_status), "%s", s->status);

    ui_capture_begin(out, cap);
    s->input[0] = 0;
    snprintf(s->input, sizeof(s->input), "%s", cmd);
    s->icur = (int)strlen(s->input);
    s->pinyin[0] = 0; s->ncand = 0;
    s->busy = 0;
    submit_turn(s, NULL, NULL, 0);
    size_t n = ui_capture_end();

    /* 捕获的第一行是 submit_turn 写下的 "你> /cmd"，工具结果从下一行开始 */
    if (n && out[0]) {
        char *nl = strchr(out, '\n');
        if (nl) memmove(out, nl + 1, strlen(nl + 1) + 1);
        else out[0] = 0;
    }
    out[cap ? cap - 1 : 0] = 0;

    snprintf(s->input, sizeof(s->input), "%s", save_input);
    snprintf(s->pinyin, sizeof(s->pinyin), "%s", save_pinyin);
    snprintf(s->status, sizeof(s->status), "%s", save_status);
    s->icur = save_icur; s->ncand = save_ncand; s->sel = save_sel;
    s->busy = save_busy; s->hist.scroll = save_scroll;
    return 0;
}

static int agent_exec_one(ui_state_t *s, const char *cmd, char *out, size_t cap,
                          long timeout_ms, long *ms, int *truncated, int *internal)
{
    *internal = agent_is_internal_cmd(cmd);
    char pbuf[800];
    if (skills_ensure(cmd, pbuf, sizeof(pbuf)) == 0 && pbuf[0])
        logline("main agent skill：%.120s", pbuf);

    if (*internal) {
        long t0 = (long)ETICK();
        int rc = agent_internal_exec(s, cmd, out, cap);
        *ms = (long)ETICK() - t0;
        *truncated = 0;
        return rc;
    }
    tool_result_t *r = tool_sh(cmd, out, cap, timeout_ms);
    *ms = r->ms;
    *truncated = r->truncated;
    return r->rc;
}

/* 子 agent fork 后继承这个指针；它指向父进程栈上的 ui 状态，fork 后是 COW 副本，地址仍有效。 */
static int agent_internal_exec_global(const char *cmd, char *out, size_t cap)
{
    return agent_internal_exec(g_cmd_ui, cmd, out, cap);
}

/* 第六十轮：key_dispatch 只拿到键码，Shift 状态由轮询侧在弹出该键时记录下来 */
static int g_key_shift = 0;
static int g_key_ctrl = 0;      /* 第六十五轮：Ctrl / Alt 由轮询侧随键一起给出 */
static int g_key_alt = 0;

static void ime_sync(ui_state_t *s, ime_t *im);

/* 一个按键的完整处理：IME 组合、退格、候选上屏、回车提交。
 * 键盘事件和脚本回放（AGO_KEYS）都走这里，路径只有一条。 */
static void key_dispatch(int code, ui_state_t *s, ime_t *im, fb_t *fb, text_t *tx,
                         int have_font, int have_ime, int *ascii_mode)
{
    if (code == KEY_ENTER || code == KEY_KPENTER) {
        /* 真机实测（USB 键盘 nihao+Enter）：原来直接 submit，input 还是空的，
         * 屏幕上只有拼音闪烁、什么都不发 —— 因为 commit 只挂在"空格/数字键"上。
         * 回车必须先把候选上屏（首选），再发送；这才是任何输入法的行为。 */
        if (s->pinyin[0]) {
            const char *r = s->ncand ? ime_top(im) : s->pinyin;
            if (r && *r) push_utf8(s, r);
            s->pinyin[0] = 0;
            ime_reset(im);
            ime_sync(s, im);
            logline("ENTER 先上屏 -> input=\"%s\"", s->input);
        }
        logline("ENTER input=\"%s\" pinyin=\"%s\"", s->input, s->pinyin);
        if (g_load_busy) {                /* 第六十七轮：装载中按回车不叠任务 */
            ui_hist_add(s, "AI> 引擎还在装载（Ctrl+C 可取消）", C_WARN);
            ui_set_status(s, "装载引擎…（Ctrl+C 取消）");
            if (have_font) ui_render(fb, tx, s);
            return;
        }
        if (g_ask_busy) {                 /* 上一轮还在生成：不要叠两个 ask 子进程抢同一个引擎 */
            ui_hist_add(s, "AI> 上一轮还在生成（Ctrl+C 可中断）", C_WARN);
            ui_set_status(s, "推理中…（Ctrl+C 中断）");
            if (have_font) ui_render(fb, tx, s);
            return;
        }
        submit_turn(s, fb, tx, have_font);
        return;
    }
    /* 第六十五轮：Ctrl / Alt 组合键。修饰键是"状态"，这里按"键 + 当时修饰键"解释语义。
     * Ctrl+A/E 行首行尾、Ctrl+U/K 删到行首/行尾、Ctrl+W 删前一个词、Ctrl+Left/Right 按词移动、
     * Ctrl+C 清空当前输入（对话进行中不清屏，只把这一行输入作废）、Ctrl+L 只重绘（重画不丢字）。 */
    if (g_key_ctrl || g_key_alt) {
        if (s->pinyin[0]) {                      /* 带修饰键的按键先结束拼音组字 */
            const char *r = s->ncand ? ime_top(im) : s->pinyin;
            if (r && *r) push_utf8(s, r);
            s->pinyin[0] = 0; s->ncand = 0; ime_reset(im); ime_sync(s, im);
        }
        size_t l = strlen(s->input);
        size_t cur = (size_t)(s->icur < 0 ? 0 : s->icur);
        if (cur > l) cur = l;
        const char *name = "?";
        if (g_key_alt && !g_key_ctrl) {
            /* Alt+B / Alt+F / Alt+Left / Alt+Right：与 Ctrl+Left/Right 同一个按词移动 */
            if (code == KEY_B || code == KEY_LEFT)  { cur = word_prev(s->input, cur); name = "Alt+B"; }
            else if (code == KEY_F || code == KEY_RIGHT) { cur = word_next(s->input, cur); name = "Alt+F"; }
            else { if (getenv("AGO_KBD_DEBUG")) logline("Alt 忽略键 %d", code); return; }
            s->icur = (int)cur;
            if (getenv("AGO_KBD_DEBUG")) logline("edit %s input=\"%s\" cur=%d", name, s->input, s->icur);
            if (have_font) ui_render(fb, tx, s);
            return;
        }
        switch (code) {
        case KEY_A:     cur = 0; name = "Ctrl+A(行首)"; break;
        case KEY_E:     cur = l; name = "Ctrl+E(行尾)"; break;
        case KEY_LEFT:  cur = word_prev(s->input, cur); name = "Ctrl+Left(上词)"; break;
        case KEY_RIGHT: cur = word_next(s->input, cur); name = "Ctrl+Right(下词)"; break;
        case KEY_U:     memmove(s->input, s->input + cur, l - cur + 1); cur = 0; name = "Ctrl+U(删至行首)"; break;
        case KEY_K:     s->input[cur] = 0; name = "Ctrl+K(删至行尾)"; break;
        case KEY_W:
        case KEY_BACKSPACE: { size_t p = word_prev(s->input, cur); memmove(s->input + p, s->input + cur, l - cur + 1); cur = p; name = "Ctrl+W(删前词)"; break; }
        case KEY_D:      if (cur < l) { size_t nx = u8_next(s->input, cur); memmove(s->input + cur, s->input + nx, l - nx + 1); } name = "Ctrl+D(删当前字)"; break;
        case KEY_C:
            if (g_load_busy) {                /* 第六十七轮：正在装载引擎也能取消 */
                engine_load_cancel(&g_load);
                g_load_busy = 0;
                s->busy = 0;
                ui_hist_add(s, "AI> 已取消装载（Ctrl+C，引擎已停，本轮提问作废）", C_WARN);
                ui_set_status(s, "就绪");
                s->input[0] = 0; cur = 0;
                logline("Ctrl+C 取消装载（引擎已停）");
                if (have_font) ui_render(fb, tx, s);
                return;
            }
            if (g_ask_busy) {                 /* 第六十六轮：真的把这一轮推理打断 */
                engine_ask_cancel(&g_ask);
                g_ask_busy = 0;
                g_mt.active = 0;
                s->busy = 0;
                /* E297：流式期间按了 Ctrl+C，临时行必须从历史里摘掉；
                 * 否则下一轮会带着上一轮的“思考/回答”残影重画。 */
                if (g_live_base >= 0 && s->hist.n > g_live_base) s->hist.n = g_live_base;
                g_live_base = -1;
                g_live_len = 0;
                g_live_text[0] = 0;
                g_live_answer_len = 0;
                g_live_answer_text[0] = 0;
                ui_hist_add(s, "AI> 已中断（Ctrl+C，本轮生成作废）", C_WARN);
                ui_set_status(s, "就绪");
                s->input[0] = 0; cur = 0;
                logline("Ctrl+C 中断推理（子进程已 kill）");
                if (have_font) ui_render(fb, tx, s);
                return;
            }
            /* 空闲态 Ctrl+C = 复制：输入行有字就复制它，否则复制历史最后一行 */
            s->pinyin[0] = 0; s->ncand = 0; ime_reset(im); ime_sync(s, im);
            if (l > 0) {
                clip_put(s->input, l);
                ui_set_status(s, "已复制输入行 %d 字节（Ctrl+V 粘贴）", g_clip_len);
                logline("clip: 复制 %d 字节（来源=输入行）", g_clip_len);
            } else if (s->hist.n > 0) {
                const char *last = s->hist.text[s->hist.n - 1];
                clip_put(last, strlen(last));
                ui_set_status(s, "已复制最后一行 %d 字节（Ctrl+V 粘贴）", g_clip_len);
                logline("clip: 复制 %d 字节（来源=历史末行）", g_clip_len);
            } else {
                ui_set_status(s, "剪贴板为空：输入行和历史都没有东西可复制");
                logline("clip: 空闲 Ctrl+C 但没有可复制内容");
            }
            name = "Ctrl+C(复制)"; break;
        case KEY_X: {     /* 剪切当前输入行 */
            clip_put(s->input, l);
            s->input[0] = 0; cur = 0;
            ui_set_status(s, "已剪切 %d 字节到剪贴板", g_clip_len);
            logline("clip: 剪切 %d 字节，输入行已清空", g_clip_len);
            name = "Ctrl+X(剪切)"; break;
        }
        case KEY_V: {     /* 把剪贴板插到光标处 */
            if (g_clip_len <= 0) {
                ui_set_status(s, "剪贴板为空（先用 Ctrl+C 或 Ctrl+X）");
                logline("clip: 粘贴失败，剪贴板为空");
                return;
            }
            size_t room = sizeof(s->input) - 1 - l;
            size_t add = (size_t)g_clip_len < room ? (size_t)g_clip_len : room;
            /* 裁剪必须落在 UTF-8 边界上：否则末尾留半个多字节字符，渲染成乱码 */
            while (add > 0 && add < (size_t)g_clip_len && ((unsigned char)g_clip[add] & 0xC0) == 0x80) add--;
            memmove(s->input + cur + add, s->input + cur, l - cur + 1);
            memcpy(s->input + cur, g_clip, add);
            cur += add;
            ui_set_status(s, "已粘贴 %zu 字节", add);
            logline("clip: 粘贴 %zu/%d 字节 -> 输入行 %zu 字节", add, g_clip_len, l + add);
            name = "Ctrl+V(粘贴)"; break;
        }
        case KEY_L:     name = "Ctrl+L(重绘)"; break;
        default:
            if (getenv("AGO_KBD_DEBUG")) logline("Ctrl 忽略键 %d（不产生字符）", code);
            return;
        }
        s->icur = (int)cur;
        if (getenv("AGO_KBD_DEBUG")) logline("edit %s input=\"%s\" cur=%d/%zu", name, s->input, s->icur, strlen(s->input));
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    if (code == KEY_TAB) {
        if (s->pinyin[0]) { const char *r = s->ncand ? ime_top(im) : s->pinyin;
            if (r && *r) push_utf8(s, r); s->pinyin[0] = 0; s->ncand = 0; ime_reset(im); ime_sync(s, im); }
        tab_complete(s);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    if (code == KEY_BACKSPACE) {
        if (s->pinyin[0]) { ime_backspace(im); ime_sync(s, im); }
        else {
            size_t cur = (size_t)(s->icur < 0 ? 0 : s->icur);
            size_t l = strlen(s->input);
            if (cur > l) cur = l;
            /* 删光标左边一个完整字符（UTF-8 不切半），不是删末尾 */
            size_t prev = u8_prev(s->input, cur);
            if (cur > prev) { memmove(s->input + prev, s->input + cur, l - cur + 1); s->icur = (int)prev; }
        }
        if (getenv("AGO_KBD_DEBUG")) logline("edit BS input=\"%s\" cur=%d", s->input, s->icur);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    /* 第六十一轮：左右/Home/End/Delete —— 真键盘改错字的最基本要求 */
    if (code == KEY_LEFT || code == KEY_RIGHT || code == KEY_HOME || code == KEY_END
        || code == KEY_DELETE) {
        if (s->pinyin[0]) {                      /* 拼音未上屏时不改光标，先按输入法规则 */
            if (getenv("AGO_KBD_DEBUG")) logline("edit 忽略 %d（拼音未上屏 pinyin=\"%s\"）", code, s->pinyin);
            return;
        }
        size_t l = strlen(s->input);
        size_t cur = (size_t)(s->icur < 0 ? 0 : s->icur);
        if (cur > l) cur = l;
        if (code == KEY_LEFT)  cur = u8_prev(s->input, cur);
        if (code == KEY_RIGHT) cur = u8_next(s->input, cur);
        if (code == KEY_HOME)  cur = 0;
        if (code == KEY_END)   cur = l;
        if (code == KEY_DELETE) {
            size_t nx = u8_next(s->input, cur);
            if (nx > cur) memmove(s->input + cur, s->input + nx, l - nx + 1);
        }
        s->icur = (int)cur;
        if (getenv("AGO_KBD_DEBUG")) logline("edit %d input=\"%s\" cur=%d/%zu", code, s->input, s->icur, l);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    if (code == KEY_ESC) {                       /* ESC = 中/英 模式切换 */
        *ascii_mode = !*ascii_mode;
        s->pinyin[0] = 0; s->ncand = 0;
        ime_reset(im);
        ui_set_status(s, *ascii_mode ? "英文模式（ESC 切回中文）" : "中文模式");
        logline("input mode -> %s", *ascii_mode ? "ASCII" : "IME");
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    /* 数字键选候选（1..9），没有候选时当普通字符 */
    if (code >= KEY_1 && code <= KEY_9 && s->ncand) {
        const char *r = ime_pick(im, code - KEY_1);
        if (r) push_utf8(s, r);
        ime_sync(s, im);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    /* 第六十八轮：一次拿整串（DE 的 ü/ö/ä、FR 的 é/ç 是两字节 UTF-8，
     * 只取一个字节会把 0xC3 塞进输入行，界面就是乱码）。 */
    char kbch[8] = {0};
    int kbn = input_key_utf8(code, g_key_shift, kbch, sizeof(kbch));
    if (!kbn) return;
    unsigned char ch = (kbn == 1) ? (unsigned char)kbch[0] : 0;
    if (getenv("AGO_KBD_DEBUG"))
        logline("key 生效 code=%d shift=%d bytes=%d '%s'", code, g_key_shift, kbn, kbch);
    /* 第七十轮实测缺陷（/tmp/r70d.log）：输入行以 '/' 开头时，眼睛看着打 "/kbd de"，
     * 空格却把拼音缓冲 "de" 当候选上屏成「地」——命令参数全被输入法吃掉，
     * /kbd de、/pull <url>、/task !ls 这类纯 ASCII 命令根本打不中。
     * 规则：斜杠命令整行走 ASCII，字母不进输入法、空格就是空格。 */
    int cmd_mode = (s->input[0] == '/');
    /* 大写不进输入法：Shift+A 就是要一个 A，不是拼音 */
    if (ch >= 'a' && ch <= 'z' && have_ime && !*ascii_mode && !cmd_mode) {
        ime_feed(im, (char)ch);
        ime_sync(s, im);
    } else if (ch == ' ') {
        if (cmd_mode) { push_utf8(s, " "); }
        else if (s->ncand) {                           /* 有候选：空格上屏首选 */
            const char *r = ime_top(im);
            if (r) push_utf8(s, r);
            ime_sync(s, im);
        } else if (s->pinyin[0]) {
            /* 没有候选：把原始字母当英文上屏（标准输入法行为），
             * 否则这个对话框里根本打不出英文 */
            push_utf8(s, s->pinyin);
            s->pinyin[0] = 0;
            ime_reset(im);
            ime_sync(s, im);
            push_utf8(s, " ");
        } else {
            push_utf8(s, " ");
        }
    } else {
        /* 第六十三轮：拼音还没上屏时先把它落定，再接当前字符。
         * 实测缺陷（r63-a.log）：ASCII 模式下打 "/task stop t1"，字母 t 留在拼音缓冲里、
         * 数字 1 直接按 icur 插进 input，回车时拼音才"上屏"—— 结果 input 变成
         * "/task stop 1t"，命令解析成 prompt="stop 1t"，/task stop 永远打不中。
         * 标准输入法的行为：输入非字母键先结束当前组字；有候选且按 1-9 则选候选。 */
        int picked = 0;
        if (s->pinyin[0]) {
            if (s->ncand && ch >= '1' && ch <= '9') {
                const char *r = ime_pick(im, ch - '1');
                if (r && *r) {
                    push_utf8(s, r);
                    picked = 1;
                    if (getenv("AGO_KBD_DEBUG")) logline("cand 数字选 %c -> %s", ch, r);
                }
            }
            if (!picked) {
                const char *r = s->ncand ? ime_top(im) : s->pinyin;
                if (r && *r) push_utf8(s, r);
            }
            s->pinyin[0] = 0; s->ncand = 0;
            ime_reset(im); ime_sync(s, im);
        }
        if (!picked) {
            push_utf8(s, kbch);
            if (getenv("AGO_KBD_DEBUG")) logline("push '%s' -> input=\"%s\" icur=%d", kbch, s->input, s->icur);
        }
    }
    if (have_font) ui_render(fb, tx, s);
}

/* 输入法状态同步到 UI（候选条要跟键盘一致） */
static void ime_sync(ui_state_t *s, ime_t *im)
{
    snprintf(s->pinyin, sizeof(s->pinyin), "%s", im->buf);
    s->ncand = im->ncand;
    s->sel = im->sel;
    for (int i = 0; i < im->ncand && i < 9; i++)
        snprintf(s->cand[i], sizeof(s->cand[i]), "%s", im->cand[i]);
}

/* PID1 不能像普通进程那样 _exit(0)：内核会认为 init 被杀，直接
 * Kernel panic - Attempted to kill init!。BusyBox 的 reboot/poweroff 是向
 * PID1 发信号，由 init 负责 sync + reboot 系统调用；E299b 实测 reboot
 * 只发 SIGTERM，旧 on_term 直接 _exit(0)，串口立即 panic。
 * 这里按信号分派：TERM=重启，USR1=停机，USR2=关机；任何 reboot 失败都
 * 保持 PID1 存活，宁可不重启也不能让内核 panic。 */
static void power_action(int cmd, const char *why)
{
    if (getpid() != 1) _exit(0);          /* 测试模式允许正常退出 */
    logline("%s: sync + reboot(cmd=%d)", why, cmd);
    sync();
    if (reboot(cmd) != 0) logline("%s: reboot 失败 errno=%d，PID1 保持存活", why, errno);
    while (1) pause();                    /* 系统调用失败时绝不退出 PID1 */
}
static void on_term(int sig) { (void)sig; power_action(RB_AUTOBOOT, "SIGTERM"); }
static void on_halt(int sig) { (void)sig; power_action(RB_HALT_SYSTEM, "SIGUSR1"); }
static void on_poweroff(int sig) { (void)sig; power_action(RB_POWER_OFF, "SIGUSR2"); }

/* 装机后自检：从 sysfs 枚举目标盘的分区，不靠设备名猜。
 * 之前这里按 "/dev/%s1" 拼，NVMe 上拼成 /dev/nvme0n11（真实是 nvme0n1p1），
 * 装盘成功却打"内核没看到新分区"，把正常盘误报成坏盘。 */
static int log_disk_parts(const char *disk)
{
    const char *base = strrchr(disk, '/');
    base = base ? base + 1 : disk;
    char pdir[240];
    snprintf(pdir, sizeof(pdir), "/sys/block/%s", base);
    DIR *pd = opendir(pdir);
    if (!pd) { logline("装机: 自检打不开 %s errno=%d", pdir, errno); return 0; }
    int n = 0;
    struct dirent *pe;
    while ((pe = readdir(pd))) {
        if (pe->d_name[0] == '.' || !strcmp(pe->d_name, base)) continue;
        char sysp[320], devp[160];
        snprintf(sysp, sizeof(sysp), "%s/%s/partition", pdir, pe->d_name);
        if (access(sysp, F_OK) != 0) continue;      /* 非分区项 */
        snprintf(devp, sizeof(devp), "/dev/%s", pe->d_name);
        if (access(devp, F_OK) == 0) { logline("装机: 新分区就绪 %s", devp); n++; }
    }
    closedir(pd);
    return n;
}

/* 安装介质可能是 iso9660（光驱 / dd 出来的 ISO），也可能是 vfat（GPT 安装盘镜像、
 * dd 出来的 U 盘 FAT 分区）。只认 iso9660 会把 arm64 的 GPT 安装盘当成"没有资产" ——
 * 实测那一步日志只有一串 "挂 /dev/vda2 失败 errno=19"，看不出是文件系统猜错。
 * 成功返回挂上的 fs 名（此时 /install 已挂好且资产可达）。 */
static const char *medium_mount(const char *dev)
{
    /* vfat 必须显式给 iocharset：Debian 内核默认 iso8859-1，initramfs 里没装这个 nls 模块
     * 时 mount 直接 EINVAL（实测 arm64 安装盘 /dev/vda1 就是 errno=22，跟"分区表错"长得一样） */
    static const char *fss[]   = {"iso9660", "vfat"};
    static const char *opts[]  = {NULL, "iocharset=utf8"};
    for (size_t i = 0; i < sizeof(fss) / sizeof(fss[0]); i++) {
        errno = 0;
        if (mount(dev, "/install", fss[i], MS_RDONLY, opts[i]) != 0) {
            logline("装机: 挂 %s 为 %s 失败 errno=%d (%s)", dev, fss[i], errno, strerror(errno));
            continue;
        }
        if (access("/install/boot/install/p1.img", R_OK) == 0) return fss[i];
        umount("/install");
        logline("装机: %s(%s) 上没有安装资产", dev, fss[i]);
    }
    return NULL;
}

/* ---- 安装期 SSH 公钥注入 ------------------------------------------------
 * 镜像不再预置固定 authorized_keys。安装器在落盘前给一次机会：
 *   AGO_SSH_KEY=<一行公钥>        （内核参数里带空格不方便，主要用于 shell/测试）
 *   AGO_SSH_KEY_FILE=<路径>        （安装介质上的文件，适合无人值守）
 *   AGO_SSH_KEY_URL=<http(s) URL>  （从 URL 下载）
 *   AGO_SSH_KEY_SKIP=1             （明确跳过）
 * 交互安装则显示 1=粘贴 / 2=URL / 3=跳过，10 秒不选自动跳过。
 * 公钥只落到目标盘 p1 的 /agentos-ssh/authorized_keys，首启再复制到
 * /root/.ssh/authorized_keys；预制的 raw/qcow2 里没有固定公钥。 */
static void trim_text(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = 0;
    while (*s == ' ' || *s == '\t') memmove(s, s + 1, strlen(s));
}

static int looks_like_pubkey(const char *s)
{
    if (!s || !*s) return 0;
    if (strncmp(s, "ssh-", 4) && strncmp(s, "ecdsa-", 6) && strncmp(s, "sk-", 3)) return 0;
    const char *sp = strchr(s, ' ');
    return sp && sp[1] && strlen(s) >= 32 && strlen(s) <= 8192;
}

static char *read_key_text(const char *path)
{
    int f = open(path, O_RDONLY);
    if (f < 0) { logline("装机: SSH 公钥文件 %s 打不开 errno=%d", path, errno); return NULL; }
    char *b = malloc(8700);
    if (!b) { close(f); return NULL; }
    ssize_t n = read(f, b, 8192);
    close(f);
    if (n <= 0) { free(b); logline("装机: SSH 公钥文件 %s 为空", path); return NULL; }
    b[n] = 0;
    trim_text(b);
    if (!looks_like_pubkey(b)) { logline("装机: %s 不是合法 SSH 公钥（首行 %.60s）", path, b); free(b); return NULL; }
    return b;
}

static char *fetch_key_url(const char *url)
{
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) > 2048) {
        logline("装机: SSH 公钥 URL 不合法（只接受 http/https，长度 <=2048）");
        return NULL;
    }
    const char *curl = "/opt/agentos/bin/curl";
    if (access(curl, X_OK) != 0) { logline("装机: 缺 %s，无法从 URL 下载公钥", curl); return NULL; }
    int p[2];
    if (pipe(p) != 0) return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        execl(curl, "curl", "-fsSL", "--max-time", "20", url, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    char *b = malloc(8700);
    ssize_t n = 0;
    if (b) {
        while (n < 8192) {
            ssize_t r = read(p[0], b + n, (size_t)(8192 - n));
            if (r <= 0) break;
            n += r;
        }
    }
    close(p[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (!b) return NULL;
    if (n <= 0) { free(b); logline("装机: URL 下载公钥失败（curl status=%d）", WIFEXITED(st) ? WEXITSTATUS(st) : -1); return NULL; }
    b[n] = 0;
    trim_text(b);
    if (!looks_like_pubkey(b)) { logline("装机: URL 返回的不是合法 SSH 公钥（%.60s）", b); free(b); return NULL; }
    logline("装机: 已从 URL 取得 SSH 公钥（%zd B）", n);
    return b;
}

static int read_line_timeout(char *buf, size_t cap, int secs)
{
    struct pollfd pf = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    int r = poll(&pf, 1, secs * 1000);
    if (r <= 0) return 0;
    if (!fgets(buf, (int)cap, stdin)) return 0;
    trim_text(buf);
    return buf[0] != 0;
}

static char *installer_ssh_key(void)
{
    char *k = NULL;
    const char *env = getenv("AGO_SSH_KEY");
    if (env && *env) { k = strdup(env); trim_text(k); if (!looks_like_pubkey(k)) { free(k); k = NULL; } }
    if (!k && getenv("AGO_SSH_KEY_FILE")) k = read_key_text(getenv("AGO_SSH_KEY_FILE"));
    if (!k && getenv("AGO_SSH_KEY_URL"))  k = fetch_key_url(getenv("AGO_SSH_KEY_URL"));
    if (k) { logline("装机: SSH 公钥已获取（%zu B），将写入目标盘 p1", strlen(k)); return k; }
    if (getenv("AGO_SSH_KEY_SKIP")) { logline("装机: AGO_SSH_KEY_SKIP 已设，跳过公钥注入（仅密码登录）"); return NULL; }

    if (!isatty(STDIN_FILENO)) {
        logline("装机: 非交互终端，跳过 SSH 公钥注入（默认密码登录 root/agentos）");
        return NULL;
    }

    printf("\r\nSSH 登录设置（10 秒后自动跳过）\r\n"
           "  1) 粘贴一行公钥（ssh-ed25519/ssh-rsa/ecdsa-...）\r\n"
           "  2) 从 http(s) URL 下载公钥\r\n"
           "  3) 跳过（安装后仅密码登录，root / agentos）\r\n"
           "选择 [1/2/3]: ");
    fflush(stdout);
    char line[64] = "";
    if (!read_line_timeout(line, sizeof(line), 10)) {
        logline("装机: 公钥注入等待超时，跳过");
        return NULL;
    }
    if (!strcmp(line, "1")) {
        printf("粘贴公钥（一行，回车结束）: ");
        fflush(stdout);
        char key[8700] = "";
        if (read_line_timeout(key, sizeof(key), 60) && looks_like_pubkey(key)) {
            logline("装机: 已读取手输公钥（%zu B）", strlen(key));
            return strdup(key);
        }
        logline("装机: 手输公钥为空或不合法，跳过");
        return NULL;
    }
    if (!strcmp(line, "2")) {
        printf("公钥 URL（http:// 或 https://）: ");
        fflush(stdout);
        char url[2048] = "";
        if (read_line_timeout(url, sizeof(url), 30)) return fetch_key_url(url);
        logline("装机: URL 输入为空，跳过");
        return NULL;
    }
    logline("装机: 选择跳过 SSH 公钥注入（仅密码登录 root/agentos）");
    return NULL;
}

/* 装机分支切到目标根/live 根前，清掉安装控制变量。目标根里的 /init 是同一个
 * agent-init，只要还能看到 AGO_INSTALL 就会再次进入安装器，把刚装好的盘或介质
 * 当成安装目标；这是 E314 实测 no-reboot 路径暴露的二次进入风险。 */
static void install_env_clear(void)
{
    unsetenv("AGO_INSTALL");
    unsetenv("AGO_INSTALL_REBOOT");
    unsetenv("AGO_INSTALL_SRC");
    unsetenv("AGO_INSTALL_FORCE");
}

int main(int argc, char **argv)
{
    (void)argc;
    env_from_cmdline();
    int is_pid1 = (getpid() == 1);
    { FILE *cf = fopen("/proc/cmdline", "r"); char cb[512] = "?"; size_t n = 0;
      if (cf) { n = fread(cb, 1, sizeof(cb)-1, cf); cb[n] = 0; fclose(cf); }
      logline("cmdline=%.300s", cb); }


    /* PID1 不读 /etc/profile，环境变量必须在这里设给子进程继承 */
    setenv("LD_LIBRARY_PATH", "/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", 0);
    setenv("GGML_BACKEND_PATH", "/opt/agentos/bin", 0);

    logline("start pid=%d %s", getpid(), is_pid1 ? "(PID1)" : "(测试模式)");
    if (is_pid1) {
        signal(SIGHUP, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        signal(SIGCHLD, SIG_DFL);   /* 不能忽略：pclose/waitpid 靠它回收子进程 */
        signal(SIGTERM, on_term);
        signal(SIGUSR1, on_halt);
        signal(SIGUSR2, on_poweroff);
        /* initramfs 启动时这些还没挂，PID1 负责挂 */
        mkdir("/dev", 0755); mkdir("/proc", 0755); mkdir("/sys", 0755);
        {   /* 挂载结果必须落日志：三个里少一个，"找不到磁盘/找不到分区"的根因就藏在静默失败后面 */
            int r1 = mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
            int r2 = mount("proc", "/proc", "proc", 0, NULL);
            int r3 = mount("sysfs", "/sys", "sysfs", 0, NULL);
            logline("挂载 dev=%d proc=%d sys=%d（0=已挂，EBUSY 属正常，其余为失败）", r1, r2, r3);
            if (r1 || r2 || r3) logline("  挂载 errno dev=%d proc=%d sys=%d", r1 ? errno : 0, r2 ? errno : 0, r3 ? errno : 0);
        }
        /* /proc 就绪后重新解析一次：main 开头那次通常还没有 /proc（详见 env_from_cmdline） */
        env_from_cmdline();
        /* 已经从安装器切到目标根：内核 cmdline 里仍有 AGO_INSTALL=auto，第二次
         * env_from_cmdline() 会把它重新塞回环境。这里必须再清一次，否则目标根的
         * /init 会再次进入安装器；E314 no-reboot 实测目标盘被当成安装目标重跑，
         * 只是因为没有 /install 资产才失败，随后才落到服务启动。 */
        if (getenv("AGO_SWITCHED_ROOT")) {
            logline("装机: 已在目标根，忽略 cmdline 的 AGO_INSTALL（避免二次安装）");
            install_env_clear();
        }
        logline("装机参数 AGO_INSTALL=%s", getenv("AGO_INSTALL") ? getenv("AGO_INSTALL") : "(无)");
        /* pty：引擎的 CLI 前端只往 /dev/tty 写，没有 devpts 连 forkpty 都失败 */
        mkdir("/dev/pts", 0755);
        if (mount("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620") == 0)
            logline("devpts ok");
        else
            logline("devpts mount failed");
        try_mount("/dev/disk/by-label/DATA", "/var/agent");
        try_mount("/dev/disk/by-label/MODELS", "/models");
        kb_layout_boot();          /* 第六十八轮：DATA 分区挂上后再读持久布局 */
        logline("lo 上电 %s", bring_up_lo() == 0 ? "ok" : "失败");
        /* AGO_SHELL=1：fork 一个子 shell 挂到 /dev/ttyS1（QEMU -serial pty 接宿主 pty）。
         * 早先的版本直接把 PID1 exec 成 sh，导致 PID1 自己的串口日志全丢——所以改成子进程，
         * 主机日志照旧走 ttyS0，同时留一条可交互通道做 guest 内取证。 */
        if (getenv("AGO_SHELL")) {
            pid_t sh = fork();
            if (sh == 0) {
                setsid();
                int c = open("/dev/ttyS1", O_RDWR);
                if (c >= 0) { dup2(c, 0); dup2(c, 1); dup2(c, 2); close(c); }
                execl("/bin/sh", "sh", "-i", (char *)NULL);
                _exit(127);
            }
            logline("AGO_SHELL: 子 shell pid=%d 挂在 /dev/ttyS1", (int)sh);
        }
    }

    /* 字体与输入法表：按候选目录探测，缺哪个报哪个 */
    static const char *dirs[] = { SHARE, "font", "../font", "/opt/agentos/share", NULL };
    const char *res = NULL;
    for (int i = 0; dirs[i]; i++) {
        char probe[256];
        snprintf(probe, sizeof(probe), "%s/latin8x16.fnt", dirs[i]);
        if (access(probe, R_OK) == 0) { res = dirs[i]; break; }
    }
    if (!res) res = SHARE;
    char p1[256], p2[256], p3[256];
    snprintf(p1, sizeof(p1), "%s/latin8x16.fnt", res);
    snprintf(p2, sizeof(p2), "%s/cjk16.fnt", res);
    snprintf(p3, sizeof(p3), "%s/pinyin.tsv", res);
    logline("res dir = %s", res);
    font_t latin, cjk; ime_t ime;
    int have_font = (font_load(&latin, p1) == 0) && (font_load(&cjk, p2) == 0);
    int have_ime  = (ime_load(&ime, p3) > 0);
    logline("fonts %s (latin=%d cjk=%d) ime %s (%d 音节)",
            have_font ? "ok" : "missing",
            have_font ? (int)latin.count : 0, have_font ? (int)cjk.count : 0,
            have_ime ? "ok" : "missing", have_ime ? ime.ntab : 0);

    if (getenv("AGO_DEBUG")) {
        system("grep -m1 flags /proc/cpuinfo > /tmp/.ci 2>&1; /opt/agentos/bin/llama-cli --version >> /tmp/.ci 2>&1; echo rc=$? >> /tmp/.ci");
        FILE *cf = fopen("/tmp/.ci", "r");
        char cl[512]; int cn = 0;
        while (cf && fgets(cl, sizeof(cl), cf) && cn < 6) {
            cl[strcspn(cl, "\n")] = 0;
            logline("  cpu| %.180s", cl); cn++;
        }
        if (cf) fclose(cf);
    }

    /* 后端探测的调用点挪到后端环境变量装配之后（见下方 hw_pick_backend 块）：
     * 原来在 32ms 就探，那时 GGML_BACKEND_PATH/LD_LIBRARY_PATH 还没设，
     * 引擎子进程起来即挂（每次开机都打一行 "engine-fail"，纯误导）。 */
    char backends[512];
    int nb = 0;


    /* 帧缓冲 */
    fb_t fb; int hw = 0;
    if (fb_open_dev(&fb, "/dev/fb0") == 0) {
    /* AGO_FBTEST=1：四象限纯色。用来把"帧缓冲写入错"和"UI 绘制错"彻底分开——
     * 16bpp 屏上如果四色块也错位/变色，问题在 fb 访问而不是 ui.c。 */
    if (getenv("AGO_FBTEST")) {
        fb_fill(&fb, 0, 0, fb.w / 2, fb.h / 2, 0x00FF0000);
        fb_fill(&fb, fb.w / 2, 0, fb.w - fb.w / 2, fb.h / 2, 0x0000FF00);
        fb_fill(&fb, 0, fb.h / 2, fb.w / 2, fb.h - fb.h / 2, 0x000000FF);
        fb_fill(&fb, fb.w / 2, fb.h / 2, fb.w - fb.w / 2, fb.h - fb.h / 2, 0x00FFFFFF);
        logline("fbtest: %dx%d %dbpp bpx=%d stride=%d 四象限已绘", fb.w, fb.h, fb.bpp, fb.bpx, fb.stride);
        if (getenv("AGO_FBTEST_STUCK")) { logline("fbtest: 停留 30s 供截屏"); sleep(30); }
    }


        hw = 1;
        logline("fb0 %dx%d %dpp bpx=%d stride=%d xoff=%d yoff=%d",
                fb.w, fb.h, fb.bpp, fb.bpx, fb.stride, fb.xoff, fb.yoff);
    }
    else if (fb_open_mem(&fb, 1024, 640) == 0) logline("fb 降级为离屏 1024x640（串口模式）");
    else { logline("无可用显示，仅串口"); return 1; }

    text_t tx = { have_font ? &latin : NULL, have_font ? &cjk : NULL, C_TEXT };
    ui_state_t ui; ui_init(&ui);
    /* 数据分区必须在历史加载之前挂好：旧顺序先 ui_hist_load() 再 datapart_setup()，
     * /var/agent 还是 squashfs 里的只读骨架，历史被判成"不可写"，
     * 重启后既没有 hist.log 也读不回上次会话。 */
    {
        char rd[128];
        if (find_root_dev(rd, sizeof(rd)) == 0) datapart_setup(rd);
    }
    ui.ctx_total = engine_ctx_total();
    vram_refresh(&ui);
    {   /* 第八十八轮：对话历史跨重启。数据分区可写才落盘，只读环境保持"仅本次会话" */
        struct stat st;
        if (stat("/var/agent", &st) == 0 && access("/var/agent", W_OK) == 0) {
            ui_hist_set_store("/var/agent/hist.log");
            ui_hist_load(&ui, "/var/agent/hist.log");
            chat_ctx_load();
        } else logline("历史: /var/agent 不可写，历史只保留本次会话");
    }
    {   /* 状态栏显示模型文件名，不带路径 */
        char mb[320] = "未加载模型";
        if (first_model(mb, sizeof(mb))) {
            const char *b = strrchr(mb, '/'); b = b ? b + 1 : mb;
            snprintf(ui.model, sizeof(ui.model), "%s", b);
        } else snprintf(ui.model, sizeof(ui.model), "%s", mb);
    }
    snprintf(ui.backend, sizeof(ui.backend), "%s", nb ? backends : "-");
    apps_ensure();   /* 应用目录 + PATH（/var/agent 可写时落盘，否则 /tmp） */
    g_cmd_ui = &ui;
    task_set_cmd_exec(agent_internal_exec_global);   /* 子 agent 也能 RUN 内置 /命令 */
    { int np = remote_init(); logline("remote: 配置里 %d 个平台，当前=%s", np, remote_current() ? remote_current() : "本地"); }
    sched_init();
    mcp_init();
    logline("mem: 已有 %d 条记忆", mem_init());
    { const char *cp = getenv("AGO_CDP_PORT"); if (cp) cdp_set_port(atoi(cp)); }
    { const char *ch = getenv("AGO_CDP_HOST"); if (ch) cdp_set_host(ch); }
    ui_set_status(&ui, "%s", is_pid1 ? "PID1 - agent loop 就绪" : "测试模式");
    if (strcmp(ui.model, "未加载模型") != 0)
        ui_hist_add(&ui, "AI> AgentOS 已启动。输入 /model 选择模型，或 /model add 下载新模型。", C_TEXT);
    else
        ui_hist_add(&ui, "AI> 未安装模型。输入 /model add 选择开源模型源，下载后 /model 切换。", C_WARN);

    /* 真对话：把一轮问答跑出来并放进对话框，然后导出一帧 PNG 留证 */
    if (nb && getenv("AGO_FRAME") && strcmp(getenv("AGO_FRAME"), "0")) {
        char model[320];
        if (first_model(model, sizeof(model))) {
            char Q[256] = "你好，用一句话介绍你自己";
            char A[4096] = {0};
            ui_hist_add(&ui, "你> 你好，用一句话介绍你自己", C_ACCENT);
            if (have_font) ui_render(&fb, &tx, &ui);
            eng_proc_t ep;
            long t0 = (long)ETICK();
            /* 慢机器（TCG/老 CPU）出 48 token 是分钟级，超时上限必须可调 */
            { long aw = getenv("AGO_ASK_WAIT") ? atol(getenv("AGO_ASK_WAIT")) : 240000;
              engine_ask(&ep, model, Q, 48, 4, A, sizeof(A), aw); }
            long dt = (long)ETICK() - t0;
            char line[5120];
            snprintf(line, sizeof(line), "AI> %s", A[0] ? A : "(引擎无输出)");
            ui_hist_add(&ui, line, C_TEXT);
            logline("chat done bytes=%zu dt=%ldms", strlen(A), dt);
            if (!A[0]) {   /* 没清洗出正文时，把原始输出抖出来看 */
                FILE *rf = fopen("/tmp/.eng", "r");
                char rl[200]; int rn = 0;
                while (rf && fgets(rl, sizeof(rl), rf) && rn < 6) { logline("  raw| %s", rl); rn++; }
                if (rf) fclose(rf);
            }
            if (have_font) { ui_render(&fb, &tx, &ui); }
            fb_write_ppm(&fb, "/tmp/agentos-frame.ppm", 1);
        }
    }
    if (have_font) ui_render(&fb, &tx, &ui);

    /* ---- 硬件自适配：不猜，读机器上真实存在的 CPU 特性与显卡节点 ---- */
    char bdir[256], bwhy[32], cpu[96];
    hw_pick_backend(bdir, sizeof(bdir), bwhy, sizeof(bwhy));
    hw_cpu_name(cpu, sizeof(cpu));
    static const char *gname[] = { "无独显", "NVIDIA", "AMD", "Intel", "DRM/未识别" };
    int nlib = dir_lib_count(bdir);
    { char feat[160]; hw_cpu_feat(feat, sizeof(feat));
      logline("hw cpu=\"%s\" tier=%d feat=%s", cpu, hw_cpu_tier(), feat[0] ? feat : "-"); }
    logline("hw gpu=%s(%d) backend=%s libs=%d (%s)",
            gname[hw_gpu_kind()], hw_gpu_kind(), bdir, nlib, bwhy);
    /* 显式指定优先：调试/取证时可以用 AGO_BACKEND 或 GGML_BACKEND_PATH 覆盖探测结果 */
    if (getenv("GGML_BACKEND_PATH") && strcmp(getenv("GGML_BACKEND_PATH"), "/opt/agentos/bin")) {
        /* 这里原来只打日志不改 LD_LIBRARY_PATH —— 实测（build/r58-d-avx512-sync.log）
         * GGML_BACKEND_PATH 写着 .../avx512，而进程 /proc/maps 里载的还是
         * /opt/agentos/bin/libggml-cpu.so.1：符号链接解析跟着 LD_LIBRARY_PATH 走，
         * 覆盖分支等于没生效。和第五十六轮给回退补 LD_LIBRARY_PATH 是同一类错误。 */
        const char *ov = getenv("GGML_BACKEND_PATH");
        int onl = dir_lib_count(ov);
        if (onl >= 2) {
            char lp[512];
            snprintf(lp, sizeof(lp), "%s:/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", ov);
            setenv("LD_LIBRARY_PATH", lp, 1);
            logline("后端由环境变量指定：%s（跳过探测结果 %s）libs=%d LD_LIBRARY_PATH 已同步",
                    ov, bdir, onl);
        } else {
            /* 第一段 initramfs 里 /opt 还没挂（真实镜像的变体库在 squashfs 里），
             * 这时 libs=0 是"还没挂上"，不是"库不全"。原来在这里直接把 env 改写成
             * base，导致后面 switch_root 之后再也看不到用户指定的变体
             * （build/r58-e-avx512-fixed.log：指定 avx512 却落了 base）。
             * 现在只提示延后，env 原样留给第二段。 */
            logline("后端由环境变量指定：%s（此阶段只有 %d 个库，可能还没挂载；保留指定，留给下一段判）",
                    ov, onl);
        }
    } else if (nlib >= 2) {          /* 库不全就别改路径，免得把能跑的环境弄坏 */
        setenv("GGML_BACKEND_PATH", bdir, 1);
        /* 后端库可能在别的目录，动态链接器要能找到它 */
        char lp[512];
        snprintf(lp, sizeof(lp), "%s:/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", bdir);
        setenv("LD_LIBRARY_PATH", lp, 1);
        logline("GGML_BACKEND_PATH=%s", bdir);
    }

    /* 现在后端路径与库路径都已就位，才做"能不能出词"的探测。
     * 顺序反了代价很实在：实测 UEFI 冷启动时先探一次必然 engine-fail（-3 信号），
     * 白等 1.3s，还把 UI 状态栏写成 engine-fail。 */
    if (getenv("AGO_PROBE_NOW")) {          /* 取证/脚本化验证：仍要同步结论 */
        nb = probe_backends(backends, sizeof(backends));
        logline("backends n=%d [%s]", nb, backends);
        g_probe_seen = 1;
    } else {
        { int t = (int)sysconf(_SC_NPROCESSORS_ONLN); if (t < 1) t = 1;
          snprintf(backends, sizeof(backends), "CPU x%d - 探测中（后台）", t); }
        nb = 1;                              /* 别让 AGO_FRAME 等依赖 nb 的分支被跳过 */
        probe_deferred_start();
    }
    snprintf(ui.backend, sizeof(ui.backend), "%s", nb ? backends : "-");

    load_kernel_modules();

    /* 帧缓冲二次探测：显卡驱动（bochs/i915/amdgpu/nouveau…）几乎都是模块，
     * /dev/fb0 只在模块加载之后才出现。之前只在 1517 行探一次（模块还没加载），
     * 于是这类机器一律"离屏"，屏幕永远是黑的 —— 本轮实测 bochs-drm 已初始化
     * （"Initialized bochs-drm 1.0.0 ... on minor 0"）却仍写着"降级为离屏"。
     * 这里补一次：拿到真 fb 就切过去，离屏那块的 calloc 释放掉。 */
    {
        /* fb_open_dev 会先 memset(fb)，所以必须开在临时结构里；失败就不能覆盖掉
         * 现有的离屏缓冲（否则后面每画一像素都写空指针） */
        fb_t hwfb;
        if (fb_open_dev(&hwfb, "/dev/fb0") == 0) {
            if (!hw) {
                fb_close(&fb);                 /* 释放离屏 calloc */
                fb = hwfb; hw = 1;
                logline("fb0(后加载) %dx%d %dpp bpx=%d stride=%d", fb.w, fb.h, fb.bpp, fb.bpx, fb.stride);
            } else if (hwfb.bpp != fb.bpp || hwfb.w != fb.w || hwfb.h != fb.h || hwfb.stride != fb.stride) {
                /* 关键：GRUB 先把屏幕设成 1024x768x16，随后 bochs-drm 模块又把模式改回 32bpp。
                 * 首次 fb_open 拿的是"模块加载前"的旧信息（16pp/2048），继续按旧 bpp 画，
                 * 每个像素只写 2 字节、行跨度也少一半 —— 实测屏幕会变成两半错位的紫色鬼影。
                 * 所以模块加载后不管开没开成功，都要重新读一次模式；变了就重开重画。 */
                logline("fb0 模式被驱动改变：%dx%d %dbpp stride=%d → %dx%d %dbpp stride=%d，重开",
                        fb.w, fb.h, fb.bpp, fb.stride, hwfb.w, hwfb.h, hwfb.bpp, hwfb.stride);
                fb_close(&hwfb);
                fb_close(&fb);
                if (fb_open_dev(&fb, "/dev/fb0") == 0) {
                    logline("fb0 重开成功 %dx%d %dbpp bpx=%d stride=%d", fb.w, fb.h, fb.bpp, fb.bpx, fb.stride);
                    if (have_font) { ui_render(&fb, &tx, &ui); }
                } else logline("fb0 重开失败，保持旧映射（画面可能错位）");
            } else {
                fb_close(&hwfb);               /* 模式没变，临时句柄关掉即可 */
            }
        } else if (!hw) logline("fb0 仍不存在（无显示驱动，保持离屏）");
    }

    /* 网卡起来了吗：装机后要能 /pull 模型 / 下载更新，没网等于半残。
     * 不假设接口名，扫 /sys/class/net 找真绑定了驱动的口再 DHCP（见 src/net.c）。 */
    {   char ifn[32], ip[32];
        if (net_up(ifn, sizeof(ifn), ip, sizeof(ip))) {
            logline("net: %s up ip=%s（%s）", ifn, ip,
                    getenv("AGO_NET_IP") ? "静态配置" : "DHCP");
            snprintf(ui.net, sizeof(ui.net), "%s %s", ifn, ip);
            /* 连通性自证：AGO_NET_TEST="host:port" 时真建一次 TCP 连接（busybox nc），
             * 连不上就如实记失败——不拿"拿到 IP"冒充"能上网" */
            {   const char *u = getenv("AGO_NET_TEST");
                if (u && *u) {
                    char host[64] = "", port[16] = "", c[600];
                    const char *cp = strchr(u, ':');
                    if (cp) {
                        snprintf(host, sizeof host, "%.*s", (int)(cp - u), u);
                        snprintf(port, sizeof port, "%s", cp + 1);
                        snprintf(c, sizeof c, "/bin/busybox nc -w 5 %s %s </dev/null >/tmp/.ntl 2>&1; echo rc=$? >>/tmp/.ntl",
                                 host, port);
                        (void)system(c);
                        FILE *nf = fopen("/tmp/.ntl", "r");
                        char nl[200] = "";
                        if (nf) { while (fgets(nl, sizeof nl, nf)) { if (strstr(nl, "rc=")) break; } fclose(nf); }
                        nl[strcspn(nl, "\n")] = 0;
                        logline("net: TCP 连接 %s:%s → %s", host, port, nl[0] ? nl : "(无输出)");
                    }
                }
            }
        } else if (ifn[0]) {
            logline("net: %s 存在但没拿到 IPv4（DHCP 无应答或链路断开）", ifn);
        } else {
            logline("net: 没找到以太网口（无网卡驱动或无线网卡）");
        }
    }

    /* 磁盘安装的形态：kernel cmdline 带 root=/dev/vda2 rootfstype=squashfs，
     * 由这里挂上真根并切进去（内核在 initramfs 场景不会自己挂 root=）。
     * 失败只记日志留在 initramfs，所以 live 盘/无盘机行为不变。 */
    /* 装机模式下绝不能切根：没带 root= 时 switch_to_real_root 会去扫所有盘找 squashfs，
     * 目标盘一旦装过 AgentOS，就会切进目标盘的只读根 —— 之后 mkdir("/install") 失败、
     * 介质 mount 全部 ENOENT，安装每轮都"失败→重启"（本轮实测就是这样循环的）。 */
    if (is_pid1) {
        if (getenv("AGO_INSTALL")) logline("装机: 不切根，安装流程留在 initramfs 里跑");
        else switch_to_real_root(argv);
    }

    /* ---- 装机模式：AGO_INSTALL=<目标盘|auto>，资产从安装介质读 ----
     * 真机上就是菜单里选 "Install AgentOS to disk"。介质既可以是光驱（/dev/sr0），
     * 也可以是 dd 了本 ISO 的 U 盘（iso9660 挂在 /dev/sdb 上一样能读），所以先"找介质"，
     * 再挑目标盘——顺序反过来会把 U 盘当成安装目标。 */
    if (getenv("AGO_INSTALL")) {
        char *tgt = NULL;
        char medium[96] = "";
        const char *medium_fs = "?";
        char assets[512] = "/install/boot/install";
        int mounted = 0;

        { int mk = mkdir("/install", 0755);
          logline("装机: mkdir /install rc=%d，可写性 access=%d%s", mk, access("/install", W_OK),
                  mk != 0 && errno == EROFS ? "（只读根，安装器不能在磁盘根上跑）" : ""); }
        /* 先把"这台机器到底有哪些块设备"打进日志：装机失败时第一现场就在这里 */
        {
            DIR *bd0 = opendir("/sys/block");
            struct dirent *be0;
            while (bd0 && (be0 = readdir(bd0))) {
                if (be0->d_name[0] == '.') continue;
                char szp[160], devp[96]; long long secs = 0;
                snprintf(szp, sizeof(szp), "/sys/block/%s/size", be0->d_name);
                FILE *sf = fopen(szp, "r"); if (sf) { if (fscanf(sf, "%lld", &secs) != 1) secs = 0; fclose(sf); }
                snprintf(devp, sizeof(devp), "/dev/%s", be0->d_name);
                logline("装机: 块设备 %-10s %6lld MB  节点%s", be0->d_name, secs * 512 / 1048576,
                        access(devp, F_OK) == 0 ? "有" : "无");
            }
            if (bd0) closedir(bd0);
        }
        const char *src = getenv("AGO_INSTALL_SRC");   /* 可选：强制指定介质 */
        if (src && !strncmp(src, "/dev/", 5)) {
            const char *fs = medium_mount(src);
            if (fs) { mounted = 1; snprintf(medium, sizeof(medium), "%s", src); medium_fs = fs; }
            else logline("装机: 指定介质 %s 上没有可读的安装资产", src);
        }
        if (!mounted) {
            DIR *bd = opendir("/sys/block");
            struct dirent *be;
            while (bd && (be = readdir(bd)) && !mounted) {
                const char *n = be->d_name;
                if (n[0] == '.' || !strncmp(n, "lo", 2) || !strncmp(n, "ram", 3)) continue;
                char dev[96];
                /* 整盘（sb）+ 分区 1..4 都试：x86 ISO 是 iso9660（整盘就挂得上），
                 * arm64 GPT 安装盘的资产在 p2（/dev/vda2）上，只试 sb1 永远找不到 */
                for (int k = 0; k <= 4 && !mounted; k++) {
                    if (k == 0) snprintf(dev, sizeof(dev), "/dev/%s", n);
                    else        snprintf(dev, sizeof(dev), "/dev/%s%d", n, k);
                    if (k && access(dev, F_OK) != 0) continue;
                    const char *fs = medium_mount(dev);
                    if (fs) { mounted = 1; snprintf(medium, sizeof(medium), "%s", dev); medium_fs = fs; }
                }
            }
            if (bd) closedir(bd);
        }
        if (!mounted) {
            /* 取证：直接读 /dev/sr0 第 16 扇区（ISO9660 PVD 应含 "CD001"），
             * 分清是"块设备打不开"还是"isofs 挂不上"——errno=19 两者都可能。 */
            int f = open("/dev/sr0", O_RDONLY);
            if (f >= 0) {
                char buf[2048];
                ssize_t r = pread(f, buf, sizeof(buf), 16 * 2048);
                logline("装机: 读 /dev/sr0@16 扇区 = %zd，标识 %.5s", r, r == 2048 ? buf + 1 : "(短读)");
                close(f);
            } else logline("装机: 打不开 /dev/sr0 (%s)", strerror(errno));
        }
        if (mounted) logline("装机: 介质 = %s（%s）", medium, medium_fs);
        else         logline("装机: 没找到带安装资产的介质（试过全部块设备）");

        char *arg = getenv("AGO_INSTALL");
        char auto_dev[64] = "";
        if (!strcmp(arg, "auto")) {
            /* 目标盘：第一个 ≥100MB 的真硬盘，且不是刚挂上的介质 */
            DIR *bd = opendir("/sys/block");
            struct dirent *be;
            while (bd && (be = readdir(bd))) {
                const char *n = be->d_name;
                if (!strncmp(n, "lo", 2) || strstr(n, "rom") || !strncmp(n, "ram", 3)) continue;
                if (strncmp(n, "vd", 2) && strncmp(n, "sd", 2) && strncmp(n, "nvme", 4) && strncmp(n, "hd", 2)) continue;
                char dev[96], szp[160];
                snprintf(dev, sizeof(dev), "/dev/%s", n);
                /* 介质可能是整盘 /dev/vda 也可能是分区 /dev/vda2：两种都要把同一块盘排除，
                 * 否则"auto"会把安装盘自己当成目标盘（本轮 arm64 装机就是这样会自毁介质） */
                if (medium[0] && !strncmp(medium, dev, strlen(dev))) {
                    char nx = medium[strlen(dev)];
                    if (nx == 0 || (nx >= '0' && nx <= '9')) continue;
                }
                snprintf(szp, sizeof(szp), "/sys/block/%s/size", n);
                FILE *sf = fopen(szp, "r"); long long secs = 0;
                if (sf) { if (fscanf(sf, "%lld", &secs) != 1) secs = 0; fclose(sf); }
                if (secs < 200000) continue;
                snprintf(auto_dev, sizeof(auto_dev), "%s", dev);
                logline("装机: auto 选中 %s（%lld MB）", auto_dev, secs * 512 / 1048576);
                break;
            }
            if (bd) closedir(bd);
            tgt = auto_dev[0] ? auto_dev : NULL;
            if (!tgt) logline("装机: auto 没找到可用硬盘");
        } else {
            tgt = arg;
        }

        logline("装机: 目标 %s，资产 %s", tgt ? tgt : "(无)", assets);
        char *ssh_key = tgt ? installer_ssh_key() : NULL;
        int rc = tgt ? install_to_disk(tgt, assets, ssh_key) : -1;
        free(ssh_key);
        logline("装机: %s (rc=%d)", rc == 0 ? "成功" : (rc == 2 ? "跳过（目标盘已装过）" : "失败"), rc);
        /* 先固定本轮的重启策略：下面切根前会清掉 AGO_INSTALL_REBOOT，若事后再看
         * 环境变量，显式 AGO_INSTALL_REBOOT=0 会被误判成“未设置”，切根失败时
         * 反而走默认重启。 */
        int reboot_wanted = !getenv("AGO_INSTALL_REBOOT") ||
                            strcmp(getenv("AGO_INSTALL_REBOOT"), "0") != 0;
        if (rc == 2) {
            /* 不擦盘、也不自动重启回介质：真机上那样会"装一次 → 重启 → 再擦一次"死循环。
             * 停在这里，把怎么继续写在串口/屏幕上。 */
            logline("装机: 目标盘已有 AgentOS，本轮不写盘；把启动顺序改成硬盘即可进系统（重装加 AGO_INSTALL_FORCE=1）");
            if (!reboot_wanted) {
                /* 无重启取证/无人值守路径：目标盘已有可启动系统，应该切进去继续跑，
                 * 而不是关机。这里不写盘，只卸载介质、清安装环境后切目标 p2。 */
                logline("装机: AGO_INSTALL_REBOOT=0，目标盘已装过但不重启，切到已有目标根继续启动");
                if (mounted) umount("/install");
                sync();
                install_env_clear();
                switch_to_real_root(argv);
                logline("装机: 切已有目标根失败，留在安装器 initramfs（cbmcpd 不在此环境）");
                goto install_path_done;
            }
            sync(); sync();
            reboot(RB_POWER_OFF);
            sleep(3);
        }
        if (rc == 0) {
            sync(); sync();
            int n1 = tgt ? log_disk_parts(tgt) : 0;
            if (!n1) logline("装机: 目标盘 %s 上还没看到分区节点（BLKRRPART 可能被占用）", tgt ? tgt : "(无)");
        }
        if (rc != 0 && rc != 2) {
            /* 装机失败（尤其是 auto 没找到硬盘：NVMe/USB 桥/RAID 都可能认不出来）时
             * 绝不能重启 —— 真机上会"失败 → 重启 → 又从介质起来 → 再失败"死循环，
             * 用户什么也用不了。改成直接进 live（介质里就有完整系统 + 内置模型）。
             * 先 umount /install：media_live_root() 要重新 mount 介质，已挂载会 EBUSY；
             * 提前卸载才能让回退 live 真正挂上 p2.img。 */
            logline("装机: 失败但继续进 live（不重启），可从 /install 重试或先用起来");
            if (mounted) umount("/install");
        }
        if (reboot_wanted) {
            if (rc == 0 || rc == 2) {
                logline("装机: 重启进磁盘");
                if (mounted) umount("/install");
                sync();
                reboot(RB_AUTOBOOT);
                sleep(3);
            }
        } else if (rc == 0) {
            /* AGO_INSTALL_REBOOT=0 是测试/无人值守路径：装完不重启，但必须切到刚写好的
             * 目标根，不能留在 initramfs。此前这里直接落到后面的启动链，PID1 看到的是
             * initramfs 的 /opt/agentos，cbmcpd 必然缺失（E314 实测日志），而目标 p2 里
             * 其实有 cbmcpd。切根前还要清掉 AGO_INSTALL*，否则目标根的 /init 会再次
             * 进入安装器，形成二次安装。 */
            logline("装机: AGO_INSTALL_REBOOT=0，安装成功但不重启，切到目标根继续启动");
            if (mounted) umount("/install");
            sync();
            install_env_clear();
            switch_to_real_root(argv);
            logline("装机: 切目标根失败，留在安装器 initramfs（cbmcpd 不在此环境）");
            goto install_path_done;
        }
        if (rc != 0 && rc != 2) {
            /* 装不上就先让系统能跑（介质自带系统）；同样不能让 AGO_INSTALL 带进新根，
             * 否则新根的 /init 会再次进入安装器。 */
            install_env_clear();
            switch_to_real_root(argv);
        }
install_path_done:
        ;
    }

    /* 验证用：先造虚拟键盘并按键，事件由内核投递给 evdev */
    const char *vk = getenv("AGO_VKBD");
    int vkfd = -1;
    if (vk && *vk) {
        vkfd = vkbd_dev_open();
        const char *node = find_input_by_name("AgentOS Virtual Keyboard");
        if (vkfd >= 0 && node) { logline("vkbd node=%s", node); setenv("AGO_KBD", node, 1); }
    }

    /* 先把 /dev/input 里有什么全打出来（真机上"键盘没反应"的第一现场就是这里） */
    input_log_devices();
    static kbd_t kbs[KBD_MAX];
    int nkbd = input_bind_keyboards(kbs, KBD_MAX, getenv("AGO_KBD"));
    if (vkfd >= 0 && nkbd > 0) vkbd_emit(vkfd, vk);   /* 设备已打开，事件进队列 */
    if (nkbd > 0) {
        char names[256]; names[0] = 0;
        for (int i = 0; i < nkbd; i++) {
            size_t l = strlen(names);
            snprintf(names + l, sizeof(names) - l, "%s%s", i ? " + " : "", kbs[i].name);
        }
        logline("kbd ok %d 个键盘 [%s]", nkbd, names);
    } else logline("kbd none（无 /dev/input 或无键盘：退化为演示/串口模式）");

    int ascii_mode = 0;              /* 0=中文（拼音）1=英文直打 */

    /* agent 审计骨架先跑一轮，确认能力位与哈希链在这台机器上正常 */
    agent_t ag; memset(&ag, 0, sizeof(ag));
    ag.cap_mask = CAP_FS_R | CAP_FS_W | CAP_SPAWN | CAP_HALT;
    audit_init(&ag.audit);
    /* 审计链落盘：/var/agent 在数据分区上就持久，否则退回内存 */
    {
        kb_layout_boot();     /* 第六十八轮：数据分区挂好后再读一次布局（装机时选的落盘在 p3 里） */
    }
    /* SSH 服务端放在数据分区挂好之后：sshd.log 要落在 /var/agent（p3 可写、重启还在）。
     * 早先放在 net 段（~3.3s）时 p3 还没挂（~7.1s），日志要么写只读 squashfs 失败、
     * 要么写进内存，事后没法取证。 */
    if (is_pid1) sshd_spawn();
    if (is_pid1) cbmcpd_spawn();
    if (is_pid1) cb_serve_spawn();
    /* 测试/容器模式：没有 PID1 也允许起 TUI socket，方便在 chroot/QEMU 外复现 SSH 对话。
     * 生产路径仍然只在 PID1 启动，避免两个实例抢 /var/agent/tui.sock。 */
    if (is_pid1 || getenv("AGO_TUI_SERVER")) tui_server_start();
    {
        const char *logp = "/var/agent/audit.log";
        if (access("/var/agent", F_OK) != 0) mkdir("/var/agent", 0755);
        if (audit_open_log(logp) == 0) logline("audit: 落盘 %s", logp);
        else                           logline("audit: %s 打不开 errno=%d，仅内存", logp, errno);
    }

    logline("enter agent loop");
    for (ag.step = 0; ag.step < 3; ag.step++) {
        char line[128];
        snprintf(line, sizeof(line), "EXEC 01 0 0 ;");
        op_rec_t op; char args[128]; char obs[512];
        int rc = op_parse(line, &op, args, sizeof(args));
        int v  = op_validate(&ag, &op);
        int d  = (rc == 0 && v == 0) ? op_dispatch(&ag, &op, args, obs, sizeof(obs)) : -1;
        uint32_t h = audit_append(&ag.audit, ag.step, line);
        logline("step %llu op=%s verdict=%d dispatch=%d audit=%08x obs=%s",
                (unsigned long long)ag.step, line, v, d, h, d >= 0 ? obs : "denied");
        if (have_font) {
            char h2[256];
            snprintf(h2, sizeof(h2), "* %s  dispatch=%d  audit=%08x", line, d, h);
            ui_hist_add(&ui, h2, C_WARN);
            ui_render(&fb, &tx, &ui);
        }
    }
    if (hw) logline("fb 已输出到 /dev/fb0");

    /* ---- 无键盘环境（服务器/CI/串口机）的确定性回放：
     * AGO_KEYS="ni SP hao SP ENTER" 逐个喂进同一条处理链，
     * 让输入法→提交→引擎→渲染 这条链路在没有物理键盘时也能被验证 ---- */
    const char *keys = getenv("AGO_KEYS");
    if (keys && have_font) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", keys);
        for (char *c = buf; *c; c++) if (*c == ',') *c = ' ';   /* 内核命令行里用逗号分隔 */
        char *save = NULL;
        for (char *tk = strtok_r(buf, " ,", &save); tk; tk = strtok_r(NULL, " ,", &save)) {
            int code = 0;
            g_key_ctrl = g_key_alt = 0;   /* "C-u" / "A-b" 前缀只作用于紧接的一个键（第六十五轮） */
            if (tk[0] == 'C' && tk[1] == '-') { g_key_ctrl = 1; tk += 2; }
            else if (tk[0] == 'A' && tk[1] == '-') { g_key_alt = 1; tk += 2; }
            if (!strcmp(tk, "ENTER"))      code = KEY_ENTER;
            else if (!strcmp(tk, "BS"))    code = KEY_BACKSPACE;
            else if (!strcmp(tk, "ESC"))   code = KEY_ESC;
            else if (!strcmp(tk, "SP"))    code = KEY_SPACE;
            else if (!strcmp(tk, "TAB"))   code = KEY_TAB;
            /* 标点：脚本化验证 /pull 时要能打出 URL */
            else if (!strcmp(tk, "SLASH")) code = KEY_SLASH;
            else if (!strcmp(tk, "DOT"))   code = KEY_DOT;
            else if (!strcmp(tk, "DASH"))  code = KEY_MINUS;
            else if (!strcmp(tk, "PLUS"))  code = KEY_EQUAL;
            else if (!strcmp(tk, "LEFT"))  code = KEY_LEFT;
            else if (!strcmp(tk, "RIGHT")) code = KEY_RIGHT;
            else if (tk[0] >= 'a' && tk[0] <= 'z' && !tk[1]) code = KEY_A + (tk[0] - 'a');
            else if (tk[0] >= 'A' && tk[0] <= 'Z' && !tk[1] && !g_key_ctrl) code = KEY_A + (tk[0] - 'A');
            else if (tk[0] == '0' && !tk[1]) code = KEY_0;
            else if (tk[0] >= '1' && tk[0] <= '9' && !tk[1]) code = KEY_1 + (tk[0] - '1');
            if (!code && tk[0] >= 'a' && tk[0] <= 'z') {
                /* 连续字母（如 nihao）按一次一键拆开喂，模拟真实打字 */
                for (const char *c = tk; *c; c++) {
                    key_dispatch(input_char_key(*c), &ui, &ime, &fb, &tx, have_font, have_ime, &ascii_mode);
                    usleep(20000);
                }
                continue;
            }
            if (!code) continue;
            key_dispatch(code, &ui, &ime, &fb, &tx, have_font, have_ime, &ascii_mode);
            usleep(20000);
        }
        fb_write_ppm(&fb, "/tmp/agentos-frame.ppm", 1);
        logline("keys replay done hist=%d", ui.hist.n);
    }

    /* ---- 第七十二轮：跨重启续跑 ---- */
    {
        char rm[320] = "";
        int rt;
        long rcpu = sysconf(_SC_NPROCESSORS_ONLN);
        if (rcpu < 1) rcpu = 1; if (rcpu > 8) rcpu = 8;
        rt = (int)rcpu;
        long rwait = 240000;
        const char *wms = getenv("AGO_ASK_WAIT"); if (wms) rwait = atol(wms);
        if (!first_model(rm, sizeof(rm)))
            logline("跨重启恢复：没找到模型，只恢复任务列表（不能续跑）");
        task_restore(&ui, rm, rt, rwait);
        if (have_font) ui_render(&fb, &tx, &ui);
    }

    /* ---- 第八十六轮：开机预热引擎（后台装载默认模型，不阻塞 UI）----
     * 之前盘上直启后到几十秒都没有任何 [engine] 行（第八十五轮取证），
     * 用户第一条问题要先把整个模型装一遍才开算；真机上就是"开机看着像没反应"。
     * 这里只 fork 不等待，交给主循环的 load_poll_ui 收尾；AGO_PRELOAD=0 可关。
     * AGO_CMD 同时存在时不预热，免得脚本化测试的时序被预热改写（脚本自己会装）。 */
    { const char *pl = getenv("AGO_PRELOAD");
      int force_pre = pl && !strcmp(pl, "1");   /* AGO_PRELOAD=1 时连 AGO_CMD 场景也预热，用于验证"预热中提问" */
      if (have_font && !(pl && !strcmp(pl, "0")) && !g_ep_ready && !g_load_busy
          && !getenv("AGO_ASK_SYNC") && (force_pre || !getenv("AGO_CMD"))) {
          if (remote_current()) {
              logline("预热：远端 provider=%s 已启用，跳过本地模型装载", remote_current());
              goto prewarm_done;
          }
          char model[320];
          if (first_model(model, sizeof(model))) {
              long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
              if (ncpu < 1) ncpu = 1; if (ncpu > 8) ncpu = 8;
              logline("预热：后台装载 %s（线程 %ld，不阻塞输入）", model, ncpu);
              if (engine_load_begin(&g_load, model, (int)ncpu, 240000) == 0) {
                  int ldone = engine_load_poll(&g_load);
                  /* 第八十九轮：预热撞上探测在装同一台引擎时，begin 会走 ENG_LD_WAIT_OWNER，
                   * 20 s 到点按"仍在装载"返回 rc=-2。原来这里既不当 busy 也不当 ready，
                   * 预热就此静默放弃 —— 顶栏永远停在 loading，直到用户提问才被动装完。
                   * rc=-2 要按"接着等"处理：置 busy，交给主循环的 load_poll_ui 重挂 240 s 等待。 */
                  if (!ldone || g_load.rc == -2) {
                      g_load_busy = 1;
                      if (g_load.pid > 0) g_ep.pid = g_load.pid;
                      { long nc = sysconf(_SC_NPROCESSORS_ONLN); if (nc < 1) nc = 1;
                        snprintf(ui.backend, sizeof(ui.backend), "CPU x%ld - loading", nc); }
                      ui_set_status(&ui, "装载引擎…（后台预热，Ctrl+C 取消）");
                      if (have_font) ui_render(&fb, &tx, &ui);
                  } else if (g_load.rc == 0) {
                      g_ep.pid = g_load.pid; g_ep_ready = 1;
                      backend_note_ready(&ui);
                      ui_set_status(&ui, "就绪 - 引擎已预热 %ld ms", (long)ETICK() - g_load.t0);
                      if (have_font) ui_render(&fb, &tx, &ui);
                  } else logline("预热：装载判失败 rc=%d status=%d（第一问时 engine_ask 会再等）",
                                 g_load.rc, g_eng_status);
              } else logline("预热：装载子进程起不来 status=%d", g_eng_status);
          } else logline("预热：没找到 *.gguf，跳过（/pull 后需重启或 /model）");
prewarm_done: ;
      } }

    /* AGO_SKIP_PROBE=1 时根本没有后台探测进程，顶栏会一直停在“探测中”；
     * 这里在进入交互前把占位改成真实核数的 ready（第 94 轮同类缺陷的补全）。 */
    if (getenv("AGO_SKIP_PROBE") && !g_ep_ready && !g_load_busy) {
        backend_note_ready(&ui);
        if (have_font) ui_render(&fb, &tx, &ui);
    }

    /* AGO_CMD="/pull http://..."：把一串命令直接塞进输入行并回车。
     * 用途是脚本化验证（ttyS1 交互会丢字符，键盘也没法自动化），走的是同一条 dispatch 路径 */
    {   const char *cmd = getenv("AGO_CMD");
        if (cmd && *cmd) {
            ui.input[0] = 0;
            for (const char *c = cmd; *c; c++) {
                if (*c == ',' || *c == '|') { push_utf8(&ui, " "); continue; }   /* 内核命令行里用逗号代空格 */
                char one[2] = { *c, 0 };
                push_utf8(&ui, one);
            }
            logline("AGO_CMD=\"%s\"", ui.input);
            submit_turn(&ui, &fb, &tx, have_font);
            logline("AGO_CMD done hist=%d", ui.hist.n);
        }
    }


    /* ---- 鼠标：多鼠标/触摸屏，光标是软件光标（12x16，save-under 还原） ---- */
    static mouse_t mice[MOUSE_MAX];
    int nmouse = input_bind_mice(mice, MOUSE_MAX);
    if (nmouse > 0) {
        cursor_init(&fb, fb.w / 2, fb.h / 2);
        logline("mouse ok %d 个指针设备，光标已显示", nmouse);
    } else logline("mouse none（无指针设备：只用键盘）");

    /* ---- 真·对话框事件循环：键盘 → 输入法 → 引擎 → 渲染 ---- */
    /* 真机型实探：i8042 键盘在内核里 ~1.2 s 才枚举完，USB 键盘在 ~2.9 s，
     * 而 PID1 在 ~1 s 就探完了 —— 原来只探一次，于是"键盘永远不存在"。
     * 所以 idle 分支每 2 s 再扫一遍，一旦扫到就跳回这里接管键盘。 */
kbd_mode:
    if (nkbd > 0 && have_font) {
        ui_status_idle(&ui, bwhy);
        ui_render(&fb, &tx, &ui);
        logline("interactive ready（键盘 %d 个，首个 %s）", nkbd, kbs[0].name);
        /* 每 2 s 扫一次 /dev/input：USB 键盘后插也能用，不要求开机时就插着 */
        unsigned long long tick = 0;
        for (;;) {
            int code = 0, src = -1;
            /* 鼠标：移动光标 + 点「发送」按钮等价回车；点了别的地方就只记一行日志 */
            if (nmouse > 0) {
                for (int i = 0; i < nmouse; i++) {
                    mouse_ev_t me;
                    if (!input_poll_mouse(&mice[i], &me)) continue;
                    if (me.dx || me.dy) cursor_move(&fb, cursor_x() + me.dx, cursor_y() + me.dy);
                    if (me.have_abs) {
                        const mouse_t *m = &mice[i];
                        int mx = m->maxx > m->minx ? (me.ax - m->minx) * fb.w / (m->maxx - m->minx) : 0;
                        int my = m->maxy > m->miny ? (me.ay - m->miny) * fb.h / (m->maxy - m->miny) : 0;
                        cursor_move(&fb, mx, my);
                    }
                    if (me.left) {
                        int hit = ui_send_button_hit(&fb, cursor_x() + 2, cursor_y() + 6);
                        logline("mouse click at %d,%d dev=%d[%s] => %s", cursor_x(), cursor_y(), i,
                                mice[i].name, hit ? "发送按钮" : "他处");
                        if (hit) { code = KEY_ENTER; src = -1; break; }
                    }
                }
                if ((tick % 660) == 0) {
                    int madded;
                    while ((madded = input_rescan_mice(mice, &nmouse, MOUSE_MAX)) > 0) {
                        ui_set_status(&ui, "就绪 - 已接入 %d 指针设备", nmouse);
                        ui_render(&fb, &tx, &ui);
                        cursor_init(&fb, cursor_x(), cursor_y());
                    }
                }
            }
            for (int i = 0; i < nkbd; i++) {
                int c = input_poll_key(&kbs[i]);
                if (c) { code = c; g_key_shift = input_key_shifted(&kbs[i]); g_key_ctrl = input_key_ctrl(&kbs[i]); g_key_alt = input_key_alt(&kbs[i]); src = i; break; }   /* 多键盘：谁先给就算谁的，按键序不乱 */
            }
            if (!code) {
                if ((tick % 330) == 0 && sched_next_in(time(NULL)) >= 0) {
                    if (getenv("AGO_SCHED_DEBUG"))
                        logline("sched: 检查到期 now=%ld next_in=%ld n=%d", (long)time(NULL), sched_next_in(time(NULL)), sched_count());
                    if (nmouse > 0) cursor_hide();
                    sched_tick(&ui, &fb, &tx, have_font);
                    if (nmouse > 0) cursor_show();
                }
                tui_server_poll(&ui, &fb, &tx, have_font, submit_turn);
                task_poll(&ui, &fb, &tx, have_font);   /* 第六十二轮：子 agent 非阻塞回收 */
                ask_poll_ui(&ui, &fb, &tx, have_font); /* 第六十六轮：异步问答回收（Ctrl+C 可断） */
                load_poll_ui(&ui, &fb, &tx, have_font); /* 第六十七轮：装载完成即自动接着问 */
                if ((tick++ % 660) == 0) {         /* ~2 s（单轮约 3 ms） */
                    probe_collect(&ui, &fb, &tx, have_font);
                    int added;
                    while ((added = input_rescan_keyboards(kbs, &nkbd, KBD_MAX)) > 0) {
                        ui_set_status(&ui, "就绪 - 已接入 %d 个键盘", nkbd);
                        ui_render(&fb, &tx, &ui);
                    }
                }
                usleep(3000);
                continue;
            }
            if (getenv("AGO_KBD_DEBUG")) logline("key code=%d ascii=%d dev=%d[%s] pinyin=\"%s\"",
                                                 code, (int)input_key_char(code), src,
                                                 src >= 0 ? kbs[src].name : "?", ui.pinyin);
            /* 整帧重绘会把光标盖掉：先还原底图，画完再贴回去 */
            if (nmouse > 0) cursor_hide();
            key_dispatch(code, &ui, &ime, &fb, &tx, have_font, have_ime, &ascii_mode);
            if (nmouse > 0) cursor_show();
        }
    }

    logline("idle（无键盘输入源：进入定时轮询，任务到点照常执行）");
    if (!is_pid1 && !getenv("AGO_TUI_SERVER")) return 0;  /* 测试模式下跑完演示就退出，别吊着；TUI server 测试例外 */
    for (;;) {
        if (sched_next_in(time(NULL)) >= 0) sched_tick(&ui, &fb, &tx, have_font);
        static int rescans;
        tui_server_poll(&ui, &fb, &tx, have_font, submit_turn);
        task_poll(&ui, &fb, &tx, have_font);
        ask_poll_ui(&ui, &fb, &tx, have_font);
        load_poll_ui(&ui, &fb, &tx, have_font);
        probe_collect(&ui, &fb, &tx, have_font);
        if ((rescans++ % 2) == 0 && nkbd < KBD_MAX) {
            int added = input_rescan_keyboards(kbs, &nkbd, KBD_MAX);
            if (added > 0) {
                logline("kbd 后接：扫到 %d 个键盘，切回键盘模式", nkbd);
                sched_tick(&ui, &fb, &tx, have_font);
                goto kbd_mode;
            }
            int madded = input_rescan_mice(mice, &nmouse, MOUSE_MAX);
            if (madded > 0) { cursor_init(&fb, fb.w / 2, fb.h / 2); logline("mouse 后接 %d 个", nmouse); }
        }
        sleep(1);
    }
    return 0;
}
