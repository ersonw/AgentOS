/* net.c — 把机器上真实存在的以太网口拉起来并跑 DHCP
 *
 * 为什么必须做：装好的系统没有网络，AI 就没法 /pull 模型、也没法下载更新，
 * 等于"能开机但不能用"。这里不假设接口名（eth0 只是常见值），而是扫
 * /sys/class/net 挑第一个带 device 的物理网口（virtio/ena/hv_netvsc 也一样有 device），
 * 用镜像自带的 busybox udhcpc 跑一次 DHCP，再把真实拿到的 IPv4 读回来写日志。
 *
 * 判据全是现场事实：/sys/class/net/<if>/device 存在 = 有驱动绑定；SIOCGIFADDR 有地址 = DHCP 成功。
 */
#include "agentos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <termios.h>
#include <netdb.h>
#include <sys/mount.h>
#include <errno.h>
#include <sys/stat.h>

#define BUSYBOX "/bin/busybox"

/* 把 DNS 写进 /etc/resolv.conf。磁盘根的 / 是只读 squashfs，直接写会 EROFS，
 * 所以退一步：写到 /tmp/resolv.conf（tmpfs，任何形态的根都可写），再 bind-mount 盖到 /etc/resolv.conf。
 * 两条路都失败就如实写日志，不假装能解析域名。 */
int net_set_resolver(const char *dns_list)
{
    if (!dns_list || !*dns_list) return 0;
    char body[256] = "";
    char tmp[128]; snprintf(tmp, sizeof(tmp), "%s", dns_list);
    int n = 0;
    for (char *tok = strtok(tmp, " "); tok && n < 4; tok = strtok(NULL, " "), n++)
        snprintf(body + strlen(body), sizeof(body) - strlen(body), "nameserver %s\n", tok);

    FILE *f = fopen("/etc/resolv.conf", "w");
    if (f) { fputs(body, f); fclose(f); logline("dns: /etc/resolv.conf 直写成功（%d 条）", n); return 1; }
    int e1 = errno;

    /* 不依赖数据分区是否已挂载：/tmp 是 init 挂的 tmpfs，任何形态（initramfs / 只读 squashfs 根）都可写 */
    FILE *g = fopen("/tmp/resolv.conf", "w");
    if (!g) { logline("dns: /tmp 不可写 errno=%d", errno); return 0; }
    fputs(body, g); fclose(g);

    if (mount("/tmp/resolv.conf", "/etc/resolv.conf", NULL, MS_BIND, NULL) == 0) {
        logline("dns: bind-mount /tmp/resolv.conf → /etc/resolv.conf（%d 条，直写曾 errno=%d）", n, e1);
        return 1;
    }
    logline("dns: bind-mount 失败 errno=%d", errno);
    return 0;
}

/* DHCP 拿到租约后 busybox 会调这个脚本，脚本再从 udhcpc 导出的环境变量里取地址 */
static const char *UDHCPC_SCRIPT =
    "#!/bin/sh\n"
    "case \"$1\" in\n"
    "  bound|renew)\n"
    "    " BUSYBOX " ip addr flush dev $interface 2>/dev/null\n"
    "    " BUSYBOX " ip addr add $ip/$mask dev $interface\n"
    "    " BUSYBOX " ip link set $interface up\n"
    "    " BUSYBOX " ip route replace default via $router dev $interface\n"
    "    [ -n \"$dns\" ] && echo \"$dns\" > /tmp/.dns\n"
    "    ;;\n"
    "esac\n"
    "exit 0\n";

static int iface_has_device(const char *name)
{
    char p[256];
    snprintf(p, sizeof(p), "/sys/class/net/%s/device", name);
    return access(p, F_OK) == 0;
}

static int is_loopback(const char *name) { return !strcmp(name, "lo"); }

/* 挑网口：优先带 device 的物理口（含 virtio/ena/hv_netvsc），其次任何非 lo 的 eth… / en… 前缀 */
int net_pick_iface(char *out, size_t cap)
{
    DIR *d = opendir("/sys/class/net");
    if (!d) return 0;
    char fallback[64] = "";
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || is_loopback(e->d_name)) continue;
        if (iface_has_device(e->d_name)) {
            snprintf(out, cap, "%s", e->d_name);
            closedir(d);
            return 1;
        }
        if (!fallback[0] && (!strncmp(e->d_name, "eth", 3) || !strncmp(e->d_name, "en", 2)))
            snprintf(fallback, sizeof(fallback), "%s", e->d_name);
    }
    closedir(d);
    if (fallback[0]) { snprintf(out, cap, "%s", fallback); return 1; }
    return 0;
}

static int iface_ipv4(const char *ifn, char *ip, size_t cap)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 0;
    struct ifreq r; memset(&r, 0, sizeof(r));
    snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", ifn);
    int ok = 0;
    if (ioctl(s, SIOCGIFADDR, &r) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&r.ifr_addr;
        if (sin->sin_addr.s_addr) {
            snprintf(ip, cap, "%s", inet_ntoa(sin->sin_addr));
            ok = 1;
        }
    }
    close(s);
    return ok;
}

/* 返回 1 = 有 IPv4；0 = 网口没起来或没拿到租约（调用方记日志，不要假装成功） */
int net_up(char *ifname, size_t ifcap, char *ip, size_t ipcap)
{
    ifname[0] = ip[0] = 0;
    if (!net_pick_iface(ifname, ifcap)) return 0;

    char cmd[512];
    /* 先确保链路 up（有些驱动默认 down，udhcpc 会在 down 的口上一直超时） */
    snprintf(cmd, sizeof cmd, BUSYBOX " ip link set %s up >/dev/null 2>&1", ifname);
    (void)system(cmd);

    /* 有静态配置就用静态（AGO_NET_IP=192.168.1.50/24 AGO_NET_GW=192.168.1.1），
     * 没配置（绝大多数情况）就走 DHCP —— 这是默认路径，不需要用户做任何事。 */
    const char *sip = getenv("AGO_NET_IP");
    if (sip && *sip) {
        const char *gw = getenv("AGO_NET_GW");
        snprintf(cmd, sizeof cmd, BUSYBOX " ip addr add %s dev %s >/dev/null 2>&1; " BUSYBOX " ip link set %s up >/dev/null 2>&1", sip, ifname, ifname);
        (void)system(cmd);
        if (gw && *gw) {
            snprintf(cmd, sizeof cmd, BUSYBOX " route add default gw %s %s >/dev/null 2>&1", gw, ifname);
            (void)system(cmd);
        }
        {   const char *dns = getenv("AGO_NET_DNS");
            net_set_resolver((dns && *dns) ? dns : "223.5.5.5");
        }
        return iface_ipv4(ifname, ip, ipcap);
    }

    FILE *f = fopen("/tmp/udhcpc.sh", "w");
    if (f) { fputs(UDHCPC_SCRIPT, f); fclose(f); chmod("/tmp/udhcpc.sh", 0755); }
    /* -q 拿到租约就退出；-t 4 -T 3 = 最多 4 次、每次 3 秒，慢网络也不至于卡死开机 */
    snprintf(cmd, sizeof cmd,
             BUSYBOX " udhcpc -i %s -s /tmp/udhcpc.sh -q -t 4 -T 3 >/tmp/.dhcp 2>&1", ifname);
    int rc = system(cmd);
    int ok = iface_ipv4(ifname, ip, ipcap);
    if (ok) {
        char dl[160] = "";
        FILE *df = fopen("/tmp/.dns", "r");
        if (df) { if (!fgets(dl, sizeof(dl), df)) dl[0] = 0; fclose(df); }
        dl[strcspn(dl, "\n")] = 0;
        logline("net: DHCP 下发 dns=%s", dl[0] ? dl : "(无)");
        if (dl[0]) net_set_resolver(dl);
        else net_set_resolver("223.5.5.5");
    }
    if (!ok) {
        /* 拿不到就说明白原因，不要让人对着"没网"猜 */
        FILE *df = fopen("/tmp/.dhcp", "r");
        char dl[200] = "";
        if (df) { if (!fgets(dl, sizeof(dl), df)) dl[0] = 0; fclose(df); }
        dl[strcspn(dl, "\n")] = 0;
        logline("net: udhcpc rc=%d out=%.150s", rc, dl[0] ? dl : "(空)");
        /* 取证：operstate 与完整 dhcp 输出，避免只看到第一行就瞎猜 */
        {   FILE *of = fopen("/sys/class/net/eth0/operstate", "r");
            char ol[32] = "?";
            if (of) { if (!fgets(ol, sizeof ol, of)) ol[0] = 0; fclose(of); }
            ol[strcspn(ol, "\n")] = 0;
            logline("net: %s operstate=%s", ifname, ol);
        }
        {   FILE *df2 = fopen("/tmp/.dhcp", "r");
            char l[200]; int n = 0;
            while (df2 && fgets(l, sizeof l, df2) && n < 8) {
                l[strcspn(l, "\n")] = 0; logline("  dhcp| %.160s", l); n++;
            }
            if (df2) fclose(df2);
        }
    }

    return iface_ipv4(ifname, ip, ipcap);
}

/* 在伪终端里跑一条 shell 命令，输出收进 logfile。
 * 为什么需要：镜像自带的 busybox 1.30.1 的 wget 一旦 stdout 不是 tty 就 SIGSEGV
 * （实测 `busybox wget URL > /tmp/o` 必 139，接在 pty 上就正常）。
 * 这里自己开 pty，不依赖宿主的 script(1)，保证 /pull 在任何机器上都能下载。 */
int net_run_pty(const char *shcmd, const char *logfile)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    if (grantpt(master) != 0 || unlockpt(master) != 0) { close(master); return -1; }
    char *slavename = ptsname(master);
    if (!slavename) { close(master); return -1; }
    int slave = open(slavename, O_RDWR | O_NOCTTY);
    if (slave < 0) { close(master); return -1; }

    pid_t pid = fork();
    if (pid < 0) { close(master); close(slave); return -1; }
    if (pid == 0) {
        setsid();
        dup2(slave, 0); dup2(slave, 1); dup2(slave, 2);
        if (slave > 2) close(slave);
        close(master);
        execl("/bin/busybox", "busybox", "sh", "-c", shcmd, (char *)NULL);
        _exit(127);
    }
    close(slave);

    FILE *lf = logfile ? fopen(logfile, "w") : NULL;
    char buf[512];
    ssize_t n;
    while ((n = read(master, buf, sizeof(buf))) > 0) {
        if (lf) fwrite(buf, 1, (size_t)n, lf);
    }
    if (lf) fclose(lf);
    close(master);

    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* 最小 HTTP/1.1 GET（只做 http://，不碰 TLS）。
 * 为什么要自己写：镜像自带 busybox 1.30.1 的 wget 在这台 QEMU guest 里下任何文件都 SIGSEGV
 * （宿主同参数不崩，属于该 applet 的 UB）。下载是 /pull 的核心功能，不能押在一个会崩的程序上。 */
static int parse_url(const char *url, char *host, size_t hcap, int *port, char *path, size_t pcap)
{
    if (strncmp(url, "http://", 7) != 0) return 0;   /* https 不在这里处理 */
    const char *h = url + 7;
    const char *slash = strchr(h, '/');
    const char *colon = strchr(h, ':');
    size_t hl;
    if (colon && (!slash || colon < slash)) {
        hl = (size_t)(colon - h);
        *port = atoi(colon + 1);
    } else {
        hl = slash ? (size_t)(slash - h) : strlen(h);
        *port = 80;
    }
    if (hl >= hcap) return 0;
    memcpy(host, h, hl); host[hl] = 0;
    snprintf(path, pcap, "%s", slash ? slash : "/");
    return host[0] ? 1 : 0;
}

/* 返回写入字节数；-1 = 不支持或失败（调用方如实上报，不假装成功） */
long net_http_get(const char *url, const char *dst)
{
    char host[128], path[512];
    int port = 80;
    if (!parse_url(url, host, sizeof(host), &port, path, sizeof(path))) return -1;

    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct hostent *he = gethostbyname(host);   /* 域名走 busybox/glibc 的解析器 */
        if (!he || !he->h_addr_list[0]) return -1;
        memcpy(&sa.sin_addr, he->h_addr_list[0], sizeof(sa.sin_addr));
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval tv = { 20, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(s); return -1; }

    char req[900];
    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: AgentOS/pull\r\nAccept: */*\r\nConnection: close\r\n\r\n",
             path, host);
    size_t rl = strlen(req), off = 0;
    while (off < rl) {
        ssize_t w = write(s, req + off, rl - off);
        if (w <= 0) { close(s); return -1; }
        off += (size_t)w;
    }

    /* 先把响应头读完（到空行为止），再决定怎么取 body */
    char hdr[4096]; size_t hn = 0; int eoh = -1;
    while (hn < sizeof(hdr) - 1) {
        ssize_t r = read(s, hdr + hn, sizeof(hdr) - 1 - hn);
        if (r <= 0) break;
        hn += (size_t)r;
        hdr[hn] = 0;
        char *p = strstr(hdr, "\r\n\r\n");
        if (p) { eoh = (int)(p - hdr) + 4; break; }
    }
    if (eoh < 0) { close(s); return -1; }
    if (strncmp(hdr, "HTTP/1.", 7) != 0 || hdr[9] != '2') { close(s); return -1; }  /* 非 2xx 视为失败 */

    long total = 0;
    FILE *f = fopen(dst, "wb");
    if (!f) { close(s); return -1; }
    if ((size_t)eoh < hn) { fwrite(hdr + eoh, 1, hn - (size_t)eoh, f); total += (long)(hn - (size_t)eoh); }
    char buf[65536]; ssize_t r;
    while ((r = read(s, buf, sizeof(buf))) > 0) {
        fwrite(buf, 1, (size_t)r, f);
        total += r;
    }
    fclose(f); close(s);
    return total > 0 ? total : -1;
}
