/* update.c — 版本 + 从 GitHub Release 手动升级
 *
 * 升级形态（只做真能落地的）：release 里带一份 squashfs 根镜像
 * `agentos-root.squashfs`，/update apply 下载 → 校验 "hsqs" 魔数 → 直接写到
 * 当前根分区（从 /proc/self/mountinfo 里读真实设备，不写死 /dev/vda2）→ 提示重启。
 * 不做"在线替换正在运行的文件"，那是自欺欺人；半截镜像也会被魔数/大小校验挡住。
 */
#include "agentos.h"
#include "update.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#define CURL "/opt/agentos/bin/curl"
#define REPO "ersonw/AgentOS"
#define VERFILE "/opt/agentos/VERSION"

int ago_version(char *out, size_t cap)
{
    char v[128] = "";
    FILE *f = fopen(VERFILE, "r");
    if (f) { if (!fgets(v, sizeof(v), f)) v[0] = 0; fclose(f); v[strcspn(v, "\r\n")] = 0; }
    if (!v[0]) snprintf(v, sizeof(v), "%s (编译期)", AGENTOS_VERSION);
    snprintf(out, cap, "%s", v);
    return 0;
}

static const char *gh_tok(void)
{
    static char t[256]; static int done;
    if (done) return t[0] ? t : NULL;
    done = 1;
    const char *e = getenv("AGO_GH_TOKEN");
    if (e && *e) { snprintf(t, sizeof(t), "%s", e); return t; }
    char p[320];
    if (access("/var/agent", W_OK) == 0) snprintf(p, sizeof(p), "/var/agent/secrets/gh.token");
    else snprintf(p, sizeof(p), "/tmp/secrets/gh.token");
    FILE *f = fopen(p, "r");
    if (f) { if (!fgets(t, sizeof(t), f)) t[0] = 0; fclose(f); t[strcspn(t, "\r\n")] = 0; }
    return t[0] ? t : NULL;
}

static int http_get(const char *url, const char *dst)
{
    if (access(CURL, X_OK) != 0) return -1;
    char auth[300] = "", cmd[1400];
    const char *tok = gh_tok();
    if (tok) snprintf(auth, sizeof(auth), "-H 'authorization: Bearer %s'", tok);
    snprintf(cmd, sizeof(cmd),
             "%s -fsSL --connect-timeout 20 --max-time 900 -H 'user-agent: AgentOS' %s -o '%s' '%s' 2>/tmp/.upd",
             CURL, auth, dst, url);
    return system(cmd) == 0 ? 0 : -1;
}

/* 从 release JSON 里取 tag_name 与 agentos-root.squashfs 的下载地址 */
static int parse_release(const char *json, char *tag, size_t tc, char *url, size_t uc, long *size)
{
    tag[0] = url[0] = 0; *size = 0;
    const char *p = strstr(json, "\"tag_name\":\"");
    if (p) {
        p += strlen("\"tag_name\":\"");
        size_t i = 0; while (*p && *p != '"' && i + 1 < tc) tag[i++] = *p++;
        tag[i] = 0;
    }
    p = json;
    while ((p = strstr(p, "\"browser_download_url\":\""))) {
        p += strlen("\"browser_download_url\":\"");
        char u[512]; size_t i = 0;
        while (*p && *p != '"' && i + 1 < sizeof(u)) u[i++] = *p++;
        u[i] = 0;
        if (strstr(u, "agentos-root.squashfs")) {
            snprintf(url, uc, "%s", u);
            const char *sz = strstr(p, "\"size\":");
            if (sz) *size = atol(sz + 7);
            break;
        }
    }
    return tag[0] ? 0 : -1;
}

static int root_dev(char *out, size_t cap)
{
    /* mountinfo 里 squashfs 的挂载源就是根分区设备；不硬编码 vda/sda/nvme */
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) f = fopen("/proc/mounts", "r");
    if (!f) return -1;
    char line[1024];
    out[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "squashfs")) continue;
        if (!strstr(line, " / ") && !strstr(line, "/newroot")) continue;
        char *dev = NULL;
        /* mountinfo: id parent major:minor root mountpoint ... - fstype source superopts */
        char *dash = strstr(line, " - ");
        if (dash) {
            char *ft = dash + 3, *sp = strchr(ft, ' ');
            if (sp) { sp++; dev = sp; }
        } else {           /* /proc/mounts: dev mountpoint fstype opts */
            char d[256], mp[256];
            if (sscanf(line, "%255s %255s", d, mp) == 2 && !strcmp(mp, "/")) dev = d;
        }
        if (dev) {
            char t[512]; size_t i = 0;
            while (dev[i] && dev[i] != ' ' && i + 1 < sizeof(t)) { t[i] = dev[i]; i++; }
            t[i] = 0;
            if (t[0] == '/') { snprintf(out, cap, "%s", t); fclose(f); return 0; }
        }
    }
    fclose(f);
    return -1;
}

int update_check(char *out, size_t cap)
{
    char ver[160], js[512], tag[64], url[512];
    long size = 0;
    ago_version(ver, sizeof(ver));
    snprintf(js, sizeof(js), "/tmp/.rel.json");
    char api[512];
    snprintf(api, sizeof(api), "https://api.github.com/repos/%s/releases/latest", REPO);
    if (http_get(api, js) != 0) {
        /* 匿名 API 限流时用 releases/latest 的 HTML 兜底没意义——直接说清原因 */
        snprintf(out, cap, "AI> 查不到最新版本（GitHub API 不可达或被限流；可先把 token 放到 secrets/gh.token）");
        return -1;
    }
    FILE *f = fopen(js, "r");
    static char json[200000];
    int n = f ? (int)fread(json, 1, sizeof(json) - 1, f) : 0;
    if (f) fclose(f);
    if (n <= 0) { snprintf(out, cap, "AI> 版本信息为空"); return -1; }
    json[n] = 0;
    if (parse_release(json, tag, sizeof(tag), url, sizeof(url), &size) != 0) {
        snprintf(out, cap, "AI> release 里没有 tag 或根镜像资产");
        return -1;
    }
    char cur[160];
    ago_version(cur, sizeof(cur));
    if (strstr(cur, tag)) {
        snprintf(out, cap, "AI> 已是最新：%s", tag);
        return 0;
    }
    snprintf(out, cap, "AI> 当前 %s → 最新 %s（根镜像 %.0f MB）\nAI> 执行 /update apply 写入本机根分区（需重启生效）",
             cur, tag, size ? (double)size / 1048576.0 : 0.0);
    logline("update: current=%s latest=%s asset=%s size=%ld", cur, tag, url, size);
    return 1;
}

int update_apply(char *out, size_t cap)
{
    char ver[160], js[512], tag[64], url[512], dev[128];
    long size = 0;
    ago_version(ver, sizeof(ver));
    snprintf(js, sizeof(js), "/tmp/.rel.json");
    {
        char api[512];
        snprintf(api, sizeof(api), "https://api.github.com/repos/%s/releases/latest", REPO);
        if (http_get(api, js) != 0) { snprintf(out, cap, "AI> 取版本失败（API 不可达/限流）"); return -1; }
    }
    FILE *f = fopen(js, "r");
    static char json[200000];
    int n = f ? (int)fread(json, 1, sizeof(json) - 1, f) : 0;
    if (f) fclose(f);
    if (n <= 0) { snprintf(out, cap, "AI> 版本信息为空"); return -1; }
    json[n] = 0;
    if (parse_release(json, tag, sizeof(tag), url, sizeof(url), &size) != 0) {
        snprintf(out, cap, "AI> release 里没有根镜像资产 agentos-root.squashfs"); return -1;
    }
    if (strstr(ver, tag)) { snprintf(out, cap, "AI> 已是最新 %s，无需升级", tag); return 0; }
    if (root_dev(dev, sizeof(dev)) != 0) {
        snprintf(out, cap, "AI> 找不到当前根分区设备（直接 -kernel 启动的运行形态不支持原地升级）");
        return -1;
    }
    char dl[512];
    snprintf(dl, sizeof(dl), "/tmp/root.new");
    logline("update: 下载 %s → %s（%ld 字节）", url, dl, size);
    if (http_get(url, dl) != 0) { snprintf(out, cap, "AI> 下载根镜像失败"); return -1; }
    struct stat st;
    if (stat(dl, &st) != 0 || st.st_size < 1024 * 1024) { snprintf(out, cap, "AI> 下载文件过小"); return -1; }
    unsigned char m[4] = {0};
    FILE *mf = fopen(dl, "rb");
    if (mf) { size_t r = fread(m, 1, 4, mf); (void)r; fclose(mf); }
    if (memcmp(m, "hsqs", 4) != 0) {
        snprintf(out, cap, "AI> 资产不是 squashfs（%02x%02x%02x%02x），拒绝写入", m[0], m[1], m[2], m[3]);
        unlink(dl); return -1;
    }
    int ofd = open(dev, O_WRONLY);
    if (ofd < 0) { snprintf(out, cap, "AI> 打不开根分区 %s（需要 root 权限）", dev); return -1; }
    int ifd = open(dl, O_RDONLY);
    if (ifd < 0) { close(ofd); snprintf(out, cap, "AI> 打不开下载文件"); return -1; }
    static char buf[1 << 20];
    long long off = 0, total = 0;
    ssize_t r;
    while ((r = read(ifd, buf, sizeof(buf))) > 0) {
        if (pwrite(ofd, buf, (size_t)r, off) != r) { total = -1; break; }
        off += r; total += r;
    }
    fsync(ofd); close(ifd); close(ofd);
    unlink(dl);
    if (total <= 0) { snprintf(out, cap, "AI> 写入失败（%s）", dev); return -1; }
    snprintf(out, cap, "AI> 已写入 %s：%.1f MB（重启后生效：/reboot 或断电重开）", dev, (double)total / 1048576.0);
    logline("update: 写入 %s %lld 字节完成", dev, total);
    return 0;
}
