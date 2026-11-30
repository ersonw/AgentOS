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

#define BUSYBOX "/bin/busybox"

/* DHCP 拿到租约后 busybox 会调这个脚本，脚本再从 udhcpc 导出的环境变量里取地址 */
static const char *UDHCPC_SCRIPT =
    "#!/bin/sh\n"
    "case \"$1\" in\n"
    "  bound|renew)\n"
    "    " BUSYBOX " ip addr flush dev $interface 2>/dev/null\n"
    "    " BUSYBOX " ip addr add $ip/$mask dev $interface\n"
    "    " BUSYBOX " ip link set $interface up\n"
    "    " BUSYBOX " ip route replace default via $router dev $interface\n"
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
        {   FILE *rf = fopen("/etc/resolv.conf", "w");
            const char *dns = getenv("AGO_NET_DNS");
            if (rf) { fprintf(rf, "nameserver %s\n", (dns && *dns) ? dns : "223.5.5.5"); fclose(rf); }
        }
        return iface_ipv4(ifname, ip, ipcap);
    }

    FILE *f = fopen("/tmp/udhcpc.sh", "w");
    if (f) { fputs(UDHCPC_SCRIPT, f); fclose(f); chmod("/tmp/udhcpc.sh", 0755); }
    /* -q 拿到租约就退出；-t 4 -T 3 = 最多 4 次、每次 3 秒，慢网络也不至于卡死开机 */
    snprintf(cmd, sizeof cmd,
             BUSYBOX " udhcpc -i %s -s /tmp/udhcpc.sh -q -t 4 -T 3 >/tmp/.dhcp 2>&1", ifname);
    int rc = system(cmd);
    if (!iface_ipv4(ifname, ip, ipcap)) {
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
