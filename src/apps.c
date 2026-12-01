/* apps.c — 应用与技能扩展
 *
 * 目标（账本"扩展"需求）：联网时能直接拉 GitHub 仓库来编译，或下载 GitHub Release
 * 的产物装进系统。约束是系统里没有 git、没有 dpkg、没有 zip 工具链，所以：
 *   - 源码：走 codeload 的 tar.gz（不需要 git 二进制），busybox tar 解包
 *   - 产物：走 api.github.com 的 release 资产，按本机架构匹配文件名，tar.gz 解包 / 单文件装 bin
 * 判据一律是现场事实：HTTP rc、落盘字节数、解出来的目录/文件是否真的存在。
 */
#include "agentos.h"
#include "apps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <ctype.h>

#define CURL "/opt/agentos/bin/curl"

const char *apps_root(void)
{
    const char *e = getenv("AGO_APPS");
    if (e && *e) return e;
    static char buf[256];
    if (access("/var/agent", W_OK) == 0) snprintf(buf, sizeof(buf), "/var/agent/apps");
    else snprintf(buf, sizeof(buf), "/tmp/apps");
    return buf;
}

static int mkdirs(const char *d)
{
    char p[512];
    snprintf(p, sizeof(p), "%s", d);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0; mkdir(p, 0755); *s = '/';
    }
    return mkdir(p, 0755);
}

int apps_ensure(void)
{
    char p[512];
    mkdirs(apps_root());
    snprintf(p, sizeof(p), "%s/src", apps_root());  mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/bin", apps_root());  mkdir(p, 0755);
    /* bin 里有东西就直接进 PATH，装完即可用。
     * 系统自带的二进制（ssh/scp/mcp-mock/llama-cli…）都在 /opt/agentos/bin，
     * 以前只有 curl 在 09 里被单独软链到 /bin，其余一律"命令找不到"（实测
     * /sh ssh -V → sh: ssh: not found）。这里把系统 bin 一并放进来。 */
    char *old = getenv("PATH");
    snprintf(p, sizeof(p), "%s/bin:/opt/agentos/bin:%s", apps_root(), old ? old : "/bin:/sbin");
    setenv("PATH", p, 1);
    return 0;
}

static void trim(char *s)
{
    size_t l = strlen(s);
    while (l && (s[l-1] == '\n' || s[l-1] == '\r' || s[l-1] == ' ')) s[--l] = 0;
    while (*s == ' ') memmove(s, s + 1, strlen(s));
}

/* "owner/repo" / "https://github.com/owner/repo(.git)" / 其它 http(s) 直链 */
static int split_repo(const char *in, char *owner, char *repo)
{
    /* 支持两种写法：完整 GitHub 链接，或直接 "owner/repo"（不会强制用户粘 URL） */
    const char *p = strstr(in, "github.com/");
    if (!p) {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s", in);
        char *slash = strchr(tmp, '/');
        if (!slash) return -1;
        *slash = 0;
        char *r = slash + 1;
        char *q = strpbrk(r, "/?#");
        if (q) *q = 0;
        if (strlen(r) > 4 && !strcmp(r + strlen(r) - 4, ".git")) r[strlen(r) - 4] = 0;
        snprintf(owner, 64, "%s", tmp);
        snprintf(repo, 128, "%s", r);
        return (owner[0] && repo[0]) ? 0 : -1;
    }
    p += strlen("github.com/");
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", p);
    char *slash = strchr(tmp, '/');
    if (!slash) return -1;
    *slash = 0;
    snprintf(owner, 64, "%s", tmp);
    char *r = slash + 1;
    char *q = strpbrk(r, "/?#");
    if (q) *q = 0;
    if (!strcmp(r + strlen(r) - 4, ".git")) r[strlen(r) - 4] = 0;
    snprintf(repo, 128, "%s", r);
    return (owner[0] && repo[0]) ? 0 : -1;
}

static int curl_to_auth(const char *url, const char *dst, const char *authhdr);
static int write_manifest(const char *name, const char *kind, const char *path)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/manifest.tsv", apps_root());
    FILE *f = fopen(p, "a");
    if (!f) return -1;
    fprintf(f, "%s\t%s\t%s\n", name, kind, path);
    fclose(f);
    return 0;
}

/* GitHub API 匿名限流 60/h（共享出口 IP 实测直接 403 "rate limit exceeded"）。
 * 有 token 就带上（$AGO_GH_TOKEN 或 <secrets>/gh.token）；没有也不假装能拉，
 * 上层会退到 releases/latest/download/<资产名> 的直链。 */
static const char *gh_token(void)
{
    static char tok[256];
    static int loaded;
    if (loaded) return tok[0] ? tok : NULL;
    loaded = 1;
    const char *e = getenv("AGO_GH_TOKEN");
    if (e && *e) { snprintf(tok, sizeof(tok), "%s", e); return tok; }
    char p[320];
    const char *root = getenv("AGO_SECRETS");
    if (root && *root) snprintf(p, sizeof(p), "%s/gh.token", root);
    else if (access("/var/agent", W_OK) == 0) snprintf(p, sizeof(p), "/var/agent/secrets/gh.token");
    else snprintf(p, sizeof(p), "/tmp/secrets/gh.token");
    FILE *f = fopen(p, "r");
    if (f) { if (!fgets(tok, sizeof(tok), f)) tok[0] = 0; fclose(f); tok[strcspn(tok, "\r\n")] = 0; }
    return tok[0] ? tok : NULL;
}

static int curl_to(const char *url, const char *dst)
{
    return curl_to_auth(url, dst, NULL);
}

static int curl_to_auth(const char *url, const char *dst, const char *authhdr)
{
    if (access(CURL, X_OK) != 0) { logline("apps: 没有 curl，无法联网"); return -1; }
    char cmd[1400];
    snprintf(cmd, sizeof(cmd), "%s -fsSL --connect-timeout 20 --max-time 600 -H 'user-agent: AgentOS' %s -o '%s' '%s' 2>/tmp/.app",
             CURL, authhdr ? authhdr : "", dst, url);
    int rc = system(cmd);
    if (rc > 0 && (rc & 0xff) == 0) rc = (rc >> 8) & 0xff;   /* WEXITSTATUS */
    char msg[160] = "";
    FILE *pf = fopen("/tmp/.app", "r");
    if (pf) { if (!fgets(msg, sizeof(msg), pf)) msg[0] = 0; fclose(pf); }
    trim(msg);
    struct stat st;
    long sz = (stat(dst, &st) == 0) ? (long)st.st_size : 0;
    logline("apps: curl rc=%d bytes=%ld url=%s%s%s", rc, sz, url, msg[0] ? " err=" : "", msg);
    return (rc == 0 && sz > 0) ? 0 : -1;
}

int apps_git(const char *spec, char *out, size_t cap)
{
    char owner[64], repo[128];
    if (split_repo(spec, owner, repo) != 0) {
        logline("apps: 认不出仓库（要 owner/repo 或 GitHub 链接）：%s", spec);
        return -1;
    }
    apps_ensure();
    char url[512], dl[512], dir[512];
    snprintf(dl, sizeof(dl), "/tmp/app-src.tgz");
    for (int i = 0; i < 2; i++) {                    /* main → master 两个默认分支都试 */
        const char *br = i ? "master" : "main";
        snprintf(url, sizeof(url), "https://codeload.github.com/%s/%s/tar.gz/refs/heads/%s", owner, repo, br);
        if (curl_to(url, dl) == 0) break;
        if (i) { logline("apps: %s/%s 从 main 和 master 都取不到", owner, repo); return -1; }
    }
    char cmd[1200];
    snprintf(dir, sizeof(dir), "%s/src/%s", apps_root(), repo);
    snprintf(cmd, sizeof(cmd),
             "/bin/mkdir -p '%s' /tmp/app-x && rm -rf /tmp/app-x/* && "
             "/bin/busybox tar -xzf '%s' -C /tmp/app-x 2>/tmp/.app && "
             "rm -rf '%s' && mv /tmp/app-x/* '%s'", dir, dl, dir, dir);
    int rc = system(cmd);
    if (rc != 0) {
        char msg[160] = "";
        FILE *pf = fopen("/tmp/.app", "r");
        if (pf) { if (!fgets(msg, sizeof(msg), pf)) msg[0] = 0; fclose(pf); }
        trim(msg);
        logline("apps: 解包失败 rc=%d %s", rc, msg);
        return -1;
    }
    unlink(dl);
    snprintf(out, cap, "%s", dir);
    write_manifest(repo, "src", dir);
    logline("apps: 源码就位 %s（%s/%s）", dir, owner, repo);
    return 0;
}

/* 从 release JSON 里挑 url：优先名字带本机架构的，其次任意第一个 */
static int pick_asset(const char *json, const char *hint, char *name, size_t nc, char *url, size_t uc)
{
    const char *arch = "";
    struct utsname un;
    if (uname(&un) == 0) {
        if (!strcmp(un.machine, "aarch64") || !strcmp(un.machine, "arm64")) arch = "aarch64";
        else arch = "x86_64";
    }
    char first_url[512] = "", first_name[256] = "", arch_url[512] = "", arch_name[256] = "";
    const char *p = json;
    while ((p = strstr(p, "\"name\":\"")) != NULL) {
        p += 8;
        char nm[256]; size_t i = 0;
        while (*p && *p != '"' && i + 1 < sizeof(nm)) nm[i++] = *p++;
        nm[i] = 0;
        const char *bu = strstr(p, "\"browser_download_url\":\"");
        if (!bu) break;
        bu += strlen("\"browser_download_url\":\"");
        char uu[512]; size_t j = 0;
        while (*bu && *bu != '"' && j + 1 < sizeof(uu)) uu[j++] = *bu++;
        uu[j] = 0;
        if (!first_name[0]) { snprintf(first_name, sizeof(first_name), "%s", nm); snprintf(first_url, sizeof(first_url), "%s", uu); }
        if (hint && *hint && strcasestr(nm, hint) && !arch_name[0]) {
            snprintf(arch_name, sizeof(arch_name), "%s", nm); snprintf(arch_url, sizeof(arch_url), "%s", uu);
        } else if (!hint || !*hint) {
            if ((strcasestr(nm, arch) || strcasestr(nm, "universal") || strcasestr(nm, "static")) && !arch_name[0]) {
                snprintf(arch_name, sizeof(arch_name), "%s", nm); snprintf(arch_url, sizeof(arch_url), "%s", uu);
            }
        }
        p = bu;
    }
    if (arch_name[0]) { snprintf(name, nc, "%s", arch_name); snprintf(url, uc, "%s", arch_url); return 0; }
    if (first_name[0]) { snprintf(name, nc, "%s", first_name); snprintf(url, uc, "%s", first_url); return 0; }
    return -1;
}

int apps_gh(const char *spec, const char *asset_hint, char *out, size_t cap)
{
    char owner[64], repo[128];
    if (split_repo(spec, owner, repo) != 0) { logline("apps: 认不出仓库：%s", spec); return -1; }
    apps_ensure();
    char api[512], js[512];
    snprintf(api, sizeof(api), "https://api.github.com/repos/%s/%s/releases/latest", owner, repo);
    snprintf(js, sizeof(js), "/tmp/app-rel.json");
    char auth[300] = "";
    const char *tok = gh_token();
    if (tok) snprintf(auth, sizeof(auth), "-H 'authorization: Bearer %s'", tok);
    int api_ok = curl_to_auth(api, js, auth[0] ? auth : NULL) == 0;
    if (!api_ok && asset_hint && *asset_hint) {
        /* 匿名限流时的兜底：GitHub 的 latest/download 直链不需要 API */
        snprintf(api, sizeof(api), "https://github.com/%s/%s/releases/latest/download/%s", owner, repo, asset_hint);
        logline("apps: API 不可用，改用 release 直链 %s", api);
        if (curl_to_auth(api, js, NULL) != 0) return -1;   /* 这里拿到的是资产本体 */
        char dl0[512];
        snprintf(dl0, sizeof(dl0), "/tmp/app-asset");
        char cmd0[1200];
        snprintf(cmd0, sizeof(cmd0), "mv '%s' '%s'", js, dl0);
        if (system(cmd0) != 0) return -1;
        char dir0[512];
        snprintf(dir0, sizeof(dir0), "%s/src/%s", apps_root(), repo);
        snprintf(cmd0, sizeof(cmd0),
                 "/bin/mkdir -p '%s' /tmp/app-x && rm -rf /tmp/app-x/* && "
                 "/bin/busybox tar -xzf '%s' -C /tmp/app-x && rm -rf '%s' && mv /tmp/app-x/* '%s'",
                 dir0, dl0, dir0, dir0);
        /* 不是 tar.gz 的资产（单文件）直接进 bin */
        if (!strstr(asset_hint, ".tar") && !strstr(asset_hint, ".tgz")) {
            snprintf(dir0, sizeof(dir0), "%s/bin/%s", apps_root(), asset_hint);
            snprintf(cmd0, sizeof(cmd0), "cp '%s' '%s' && chmod 755 '%s'", dl0, dir0, dir0);
        }
        if (system(cmd0) != 0) { logline("apps: 直链安装失败 %s", asset_hint); return -1; }
        unlink(dl0);
        snprintf(out, cap, "%s", dir0);
        write_manifest(repo, "release", dir0);
        logline("apps: 已装 release 直链资产 %s → %s", asset_hint, dir0);
        return 0;
    }
    if (!api_ok) return -1;
    static char json[65536];
    FILE *f = fopen(js, "r");
    int n = f ? (int)fread(json, 1, sizeof(json) - 1, f) : 0;
    if (f) fclose(f);
    if (n <= 0) return -1;
    json[n] = 0;
    char nm[256], url[512];
    if (pick_asset(json, asset_hint, nm, sizeof(nm), url, sizeof(url)) != 0) {
        logline("apps: %s/%s 最新 release 没有可下载资产", owner, repo);
        return -1;
    }
    char dl[512];
    snprintf(dl, sizeof(dl), "/tmp/app-asset");
    if (curl_to(url, dl) != 0) return -1;

    char dir[512], target[512], cmd[1400];
    snprintf(dir, sizeof(dir), "%s/src/%s", apps_root(), repo);
    if (strstr(nm, ".tar.gz") || strstr(nm, ".tgz")) {
        snprintf(cmd, sizeof(cmd),
                 "/bin/mkdir -p '%s' /tmp/app-x && rm -rf /tmp/app-x/* && "
                 "/bin/busybox tar -xzf '%s' -C /tmp/app-x && rm -rf '%s' && mv /tmp/app-x/* '%s'",
                 dir, dl, dir, dir);
    } else if (strstr(nm, ".zip")) {
        snprintf(cmd, sizeof(cmd),
                 "/bin/mkdir -p '%s' /tmp/app-x && rm -rf /tmp/app-x/* && "
                 "/bin/busybox unzip -o -q '%s' -d /tmp/app-x && rm -rf '%s' && mv /tmp/app-x/* '%s'",
                 dir, dl, dir, dir);
    } else {
        /* 单文件（静态二进制最常见）：装到 bin 下，文件名取资产名 */
        snprintf(target, sizeof(target), "%s/bin/%s", apps_root(), nm);
        snprintf(cmd, sizeof(cmd), "/bin/cp '%s' '%s' && chmod 755 '%s'", dl, target, target);
        snprintf(dir, sizeof(dir), "%s", target);
    }
    int rc = system(cmd);
    struct stat st;
    if (rc != 0 || stat(dir, &st) != 0) {
        logline("apps: 安装失败 rc=%d target=%s", rc, dir);
        return -1;
    }
    unlink(dl);
    snprintf(out, cap, "%s", dir);
    write_manifest(repo, "release", dir);
    logline("apps: 已装 release 资产 %s → %s", nm, dir);
    return 0;
}

int apps_list(char *out, size_t cap)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/manifest.tsv", apps_root());
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    char line[512];
    int n = 0, used = 0;
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0]) continue;
        used += snprintf(out + used, cap - used, "AI> %s\n", line);
        n++;
        if ((size_t)used + 300 >= cap) break;
    }
    fclose(f);
    return n;
}
