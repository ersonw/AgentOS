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
#include <dirent.h>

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

/* ================= 第九十五轮：技能注册表 =================
 * 用户要求：所有命令都能被 agent 调用，应用即技能；首次调用没有说明的命令，
 * 用 --help 探测并把结果做成 skill。这里不维护白名单：可执行文件出现在
 * /opt/agentos/bin 或 $APPS/bin 里，就自动进清单；执行前由 skills_ensure()
 * 惰性探测，避免开机时把每个命令都跑一遍。
 */
#include "tool.h"

typedef struct {
    const char *name;
    const char *desc;
} skill_builtin_t;

static const skill_builtin_t g_skill_builtins[] = {
    {"agentos",  "AgentOS 自身命令总览（先 /skill show agentos）"},
    {"help",     "显示内置命令与用法"},
    {"sh",       "执行任意 shell 命令：/sh <cmd>"},
    {"apps",     "列出已装应用与入口"},
    {"git",      "从 GitHub 拉源码并编译/解包"},
    {"gh",       "从 GitHub Release 安装资产"},
    {"pull",     "下载 GGUF 模型到数据分区"},
    {"model",    "列出或切换本地模型"},
    {"provider", "管理 OpenAI/Anthropic 远端后端"},
    {"version",  "打印 AgentOS/内核/模型/后端版本"},
    {"update",   "检查或应用系统更新"},
    {"timer",    "一次性倒计时提醒"},
    {"every",    "周期提醒"},
    {"sched",    "查看/删除定时任务"},
    {"mcp",      "连接 MCP 服务并调用其工具"},
    {"cdp",      "查看/操作 Chromium CDP 标签"},
    {"skill",    "技能清单/探测/查看（本命令）"},
    {"task",     "起一个可调用命令的子 agent"},
    {"tasks",    "查看子 agent 任务"},
    {"memory",   "查看长期记忆"},
    {"recall",   "按关键词召回记忆"},
    {"devices",  "列出输入设备"},
    {"kbd",      "切换键盘布局"},
    {"clip",     "查看/设置剪贴板"},
    {"bench",    "跑一次本地引擎基准"},
    {"clear",    "清空对话"},
    {NULL, NULL}
};

const char *skills_root(void)
{
    static char buf[256];
    if (access("/var/agent", W_OK) == 0) snprintf(buf, sizeof(buf), "/var/agent/skills");
    else snprintf(buf, sizeof(buf), "/tmp/skills");
    return buf;
}

static const skill_builtin_t *skill_builtin_find(const char *name)
{
    for (int i = 0; g_skill_builtins[i].name; i++)
        if (!strcmp(g_skill_builtins[i].name, name)) return &g_skill_builtins[i];
    return NULL;
}

/* skill 名只留文件名；路径里的 / 不会变成子目录，避免 ../ 写穿 */
static int skill_sanitize(const char *in, char *out, size_t cap)
{
    const char *b = strrchr(in ? in : "", '/');
    b = b ? b + 1 : (in ? in : "");
    size_t n = 0;
    for (const char *p = b; *p && n + 1 < cap; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '+')
            out[n++] = c;
        else
            out[n++] = '_';
    }
    out[n] = 0;
    return n ? 0 : -1;
}

static int skill_path(const char *name, char *out, size_t cap)
{
    char n[128];
    if (skill_sanitize(name, n, sizeof(n)) != 0) return -1;
    snprintf(out, cap, "%s/%s.md", skills_root(), n);
    return 0;
}

/* 读已有 skill 的“探测命令：”行，用于判断同名 skill 属于哪个绝对路径。
 * 只认 skill 正文里的第一行探测命令，不把后续“同基名命令：”别名当探测目标。 */
static int skill_read_probe_cmd(const char *name, char *out, size_t cap)
{
    char p[512];
    if (skill_path(name, p, sizeof(p)) != 0) return -1;
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    char line[512];
    out[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        const char *k = strstr(line, "探测命令：");
        if (!k) continue;
        k += strlen("探测命令：");
        const char *e = strstr(k, " --help");
        if (!e) continue;
        size_t l = (size_t)(e - k);
        if (l >= cap) l = cap - 1;
        memcpy(out, k, l);
        out[l] = 0;
        fclose(f);
        return 0;
    }
    fclose(f);
    return -1;
}

/* 同名命令（如 /bin/ls 与 /usr/bin/ls）只保留第一份 --help 正文，后来路径
 * 记为别名，不覆盖已有技能，也不把后来的路径冒充成已探测命令。 */
static int skill_append_alias(const char *name, const char *cmd)
{
    char p[512];
    if (skill_path(name, p, sizeof(p)) != 0) return -1;
    FILE *f = fopen(p, "r");
    if (f) {
        char line[512];
        int seen = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, "同基名命令：") && strstr(line, cmd)) { seen = 1; break; }
        }
        fclose(f);
        if (seen) return 0;
    }
    f = fopen(p, "a");
    if (!f) return -1;
    fprintf(f, "\n同基名命令：%s（复用本技能，未覆盖探测正文）\n", cmd);
    fclose(f);
    return 0;
}

static int skill_write(const char *name, const char *body)
{
    char p[512];
    if (skill_path(name, p, sizeof(p)) != 0) return -1;
    mkdirs(skills_root());
    FILE *f = fopen(p, "w");
    if (!f) return -1;
    fprintf(f, "# %s\n\n%s\n", name, body ? body : "");
    fclose(f);
    return 0;
}

/* agentos 不是 shell 命令，而是 AgentOS 自身命令的总览；正文随 payload
 * 放在 /opt/agentos/share/skills/agentos.md，首次 /skill show agentos 时
 * 原样落到可写数据区的 skill 目录，避免把一页命令表硬编码进 C 字符串。 */
static int skill_seed_agentos(char *out, size_t cap)
{
    const char *candidates[] = {
        "/opt/agentos/share/skills/agentos.md",
        "skills/agentos.md",
        "../skills/agentos.md",
        NULL
    };
    const char *src = NULL;
    for (int i = 0; candidates[i]; i++)
        if (access(candidates[i], R_OK) == 0) { src = candidates[i]; break; }
    if (!src) {
        snprintf(out, cap, "缺 agentos skill 源（/opt/agentos/share/skills/agentos.md）");
        return -1;
    }
    FILE *rf = fopen(src, "r");
    if (!rf) { snprintf(out, cap, "读不了 %s", src); return -1; }
    char p[512];
    if (skill_path("agentos", p, sizeof(p)) != 0) { fclose(rf); snprintf(out, cap, "skill 路径不合法"); return -1; }
    mkdirs(skills_root());
    FILE *wf = fopen(p, "w");
    if (!wf) { fclose(rf); snprintf(out, cap, "写不进 %s", p); return -1; }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), rf)) > 0)
        if (fwrite(buf, 1, n, wf) != n) break;
    fclose(rf);
    fclose(wf);
    snprintf(out, cap, "已写入 skill：agentos（源 %s）", src);
    return 0;
}

int skills_probe(const char *name, char *out, size_t cap)
{
    char n[128];
    if (skill_sanitize(name, n, sizeof(n)) != 0) {
        snprintf(out, cap, "技能名不合法");
        return -1;
    }
    if (!strcmp(n, "agentos")) return skill_seed_agentos(out, cap);
    const skill_builtin_t *b = skill_builtin_find(n);
    if (b) {
        char body[400];
        snprintf(body, sizeof(body), "内置命令：%s\n用法：%s", n, b->desc);
        skill_write(n, body);
        snprintf(out, cap, "已写入 skill：%s（内置）", n);
        return 0;
    }
    const char *cmd = (strchr(name, '/') || strchr(name, '.')) ? name : n;
    char q[420];
    snprintf(q, sizeof(q), "%s --help", cmd);
    tool_result_t *r = tool_sh(q, out, cap, 5000);
    /* --help 的退出码必须是命令真的执行过。guest 实测 /usr/bin/ls 不存在时
     * shell 返回 127，但 stderr 仍有 "sh: /usr/bin/ls: not found" 字节；
     * 旧逻辑只看 bytes > 0，于是把不存在的命令也写成 ls.md，之后
     * skills_ensure 见文件存在就短路，agent 会一直以为它能用。 */
    if (!r || r->bytes == 0 || r->rc == 127 || r->rc == 126 || r->rc < 0) {
        snprintf(out, cap, "%s --help 不可用（rc=%d，未写入 skill）", cmd, r ? r->rc : -1);
        logline("skill: 拒绝 %s（rc=%d）", cmd, r ? r->rc : -1);
        return -1;
    }
    char hdr[256];
    snprintf(hdr, sizeof(hdr), "探测命令：%s --help\n退出码：%d，耗时：%ld ms%s",
             cmd, r->rc, r->ms, r->truncated ? "（输出截断）" : "");
    char body[1600];
    snprintf(body, sizeof(body), "%s\n\n%s", hdr, out);
    if (skill_write(n, body) != 0) {
        snprintf(out, cap, "help 拿到了，但 skill 写不进 %s", skills_root());
        return -1;
    }
    snprintf(out, cap, "已从 --help 建立 skill：%s", n);
    return 0;
}

/* 真正的 shell 内建命令不探测：它们没有 --help，探测只会刷无关 skill。
 * 第九十六轮把 ls/cat/grep 等外部命令从这里移走——用户要求“首次调用没有说明
 * 也要探测”，这些命令都有 --help，不能因为“常用”就跳过建 skill。 */
static int skill_is_shell_builtin(const char *n)
{
    static const char *list[] = {
        "cd","echo","export","set","unset","test","true","false","read","printf",
        "exec","exit","return","shift","ulimit","umask","wait","trap","eval","source",
        ".",":","alias","unalias","type","command","hash","jobs","fg","bg","pwd","let",
        NULL
    };
    for (int i = 0; list[i]; i++) if (!strcmp(list[i], n)) return 1;
    return 0;
}

static int skill_command_exists(const char *n)
{
    if (strchr(n, '/')) return access(n, X_OK) == 0;
    char probe[512];
    snprintf(probe, sizeof(probe), "%s/bin/%s", apps_root(), n);
    if (access(probe, X_OK) == 0) return 1;
    if (access("/opt/agentos/bin", F_OK) == 0) {
        snprintf(probe, sizeof(probe), "/opt/agentos/bin/%s", n);
        if (access(probe, X_OK) == 0) return 1;
    }
    /* PATH 里的命令一律认：/usr/local/bin、/opt/...、用户自己装的目录
     * 不一定在旧版写死的几个目录里，漏掉会让 agent 误判“命令不存在”而不建 skill。 */
    const char *path = getenv("PATH");
    if (path) {
        char copy[900], *save = NULL;
        snprintf(copy, sizeof(copy), "%s", path);
        for (char *d = strtok_r(copy, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
            if (!d[0]) d = "/";
            snprintf(probe, sizeof(probe), "%s/%s", d, n);
            if (access(probe, X_OK) == 0) return 1;
        }
    }
    return 0;
}

int skills_ensure(const char *cmd, char *out, size_t cap)
{
    if (out && cap) out[0] = 0;
    if (!cmd) return -1;
    const char *p = cmd;
    while (*p == ' ' || *p == '\t') p++;
    char n[128]; size_t l = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && l + 1 < sizeof(n)) n[l++] = *p++;
    n[l] = 0;
    if (!n[0]) return -1;

    /* 内部命令以 / 开头；/usr/bin/ls 也以 / 开头，但第一个 token 里还有第二根斜杠，
     * 那是绝对路径，不能剥成 "usr/bin/ls" 去查内置表。 */
    const char *lookup = n;
    if (n[0] == '/' && !strchr(n + 1, '/')) lookup = n + 1;

    const skill_builtin_t *b = skill_builtin_find(lookup);
    if (b) {
        char sp[512];
        if (skill_path(lookup, sp, sizeof(sp)) == 0 && access(sp, R_OK) == 0) return 0;
        /* 内置命令第一次被 agent 调用时，把它的真实说明落成 skill 文件：
         * /skill show version 之后就能直接读到，不用再猜。 */
        return skills_probe(lookup, out, cap);
    }
    if (skill_is_shell_builtin(lookup)) return 0;
    char sp[512];
    /* 先验命令是否存在，再认已有 skill。第九十九轮实测 /usr/bin/ls 不存在，
     * 但 /bin/ls 的 ls.md 已存在；若先看文件就会把不存在的绝对路径短路成可用。
     * 这里不删除同名 skill：它可能确实属于 /bin/ls，删除会毁掉正常技能。 */
    if (!skill_command_exists(n)) {
        if (skill_path(lookup, sp, sizeof(sp)) == 0 && access(sp, R_OK) == 0)
            logline("skill: %s 不存在，已有同名 skill 不当作可用入口", n);
        return -1;
    }
    if (skill_path(lookup, sp, sizeof(sp)) == 0 && access(sp, R_OK) == 0) {
        char probed[256];
        /* 绝对路径请求且已有同名 skill 来自另一路径：保留原正文，只追加别名。
         * 这样 /bin/ls 与 /usr/bin/ls 不会互相覆盖，技能正文也不会
         * 被后来的路径冒充。 */
        if (n[0] == '/' && skill_read_probe_cmd(lookup, probed, sizeof(probed)) == 0 &&
            strcmp(probed, n) != 0) {
            if (skill_append_alias(lookup, n) == 0)
                logline("skill: %s 复用 %s 的同名技能（已记别名，不覆盖）", n, probed);
            else
                logline("skill: %s 与 %s 同名，别名写入失败", n, probed);
        }
        return 0;
    }
    return skills_probe(n, out, cap);
}

/* .so / .so.1 也是 0755，但不是“命令”；不排掉会把 /opt/agentos/bin 里
 * 几十个共享库当应用列出来，agent 的技能清单会被库名淹没。 */
static int skill_is_libname(const char *n)
{
    size_t l = strlen(n);
    return (l > 3 && !strcmp(n + l - 3, ".so")) || strstr(n, ".so.");
}

static int skill_append_name(char *out, size_t cap, size_t *used, const char *name)
{
    if (!name || !name[0] || name[0] == '.' || skill_is_libname(name)) return 0;
    /* 去重：清单短，线性搜足够 */
    char needle[160];
    snprintf(needle, sizeof(needle), " %s ", name);
    if (strstr(out, needle)) return 0;
    if (*used + strlen(name) + 3 >= cap) return 0;
    *used += (size_t)snprintf(out + *used, cap - *used, "%s ", name);
    return 1;
}

static void skill_add_dir(const char *dir, char *out, size_t cap, size_t *used)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        if (!skill_is_libname(e->d_name) && access(p, X_OK) == 0)
            skill_append_name(out, cap, used, e->d_name);
    }
    closedir(d);
}

int skills_catalog(char *out, size_t cap)
{
    char built[512] = "", bins[700] = "";
    size_t bu = 0, bi = 0;
    for (int i = 0; g_skill_builtins[i].name; i++)
        bu += (size_t)snprintf(built + bu, sizeof(built) - bu, "%s ", g_skill_builtins[i].name);
    char appbin[512];
    snprintf(appbin, sizeof(appbin), "%s/bin", apps_root());
    skill_add_dir(appbin, bins, sizeof(bins), &bi);
    skill_add_dir("/opt/agentos/bin", bins, sizeof(bins), &bi);
    snprintf(out, cap,
             "内置命令：%s；应用/可执行：%s；规则：任何命令都能用 RUN: <命令> 调用；"
             "第一次遇到没有说明的命令，先 RUN: <命令> --help 探测，系统会把它写成 skill。",
             built, bins[0] ? bins : "(暂无)");
    return 0;
}

int skills_list(char *out, size_t cap)
{
    if (!cap) return -1;
    size_t used = 0;
    out[0] = 0;

#define SKILL_ADD(...) do { \
        if (used + 1 < cap) { \
            snprintf(out + used, cap - used, __VA_ARGS__); \
            used = strlen(out); \
        } \
    } while (0)

    int nbuiltin = 0;
    for (int i = 0; g_skill_builtins[i].name; i++) nbuiltin++;
    /* 首行直接给总数：工具输出只有 600 字节，1.5B 看到的清单是截断的；
     * 计数必须来自确定性头部，不能让它去数被截断的行。 */
    SKILL_ADD("内置命令（共 %d 个）：\n", nbuiltin);
    for (int i = 0; g_skill_builtins[i].name; i++) {
        if (used + 2 >= cap) break;
        SKILL_ADD("  /%s — %s\n", g_skill_builtins[i].name, g_skill_builtins[i].desc);
    }
    SKILL_ADD("应用/命令：\n");
    char appbin[512];
    snprintf(appbin, sizeof(appbin), "%s/bin", apps_root());
    const char *dirs[] = { appbin, "/opt/agentos/bin" };
    for (int di = 0; di < 2; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (used + 2 >= cap) break;
            char p[512], sp[512];
            snprintf(p, sizeof(p), "%s/%s", dirs[di], e->d_name);
            if (skill_is_libname(e->d_name) || access(p, X_OK) != 0) continue;
            if (skill_path(e->d_name, sp, sizeof(sp)) == 0 && access(sp, R_OK) == 0) {
                FILE *f = fopen(sp, "r");
                char first[160] = "";
                if (f) {
                    char l[160];
                    while (fgets(l, sizeof(l), f)) {
                        trim(l);
                        if (!l[0] || l[0] == '#') continue;
                        snprintf(first, sizeof(first), "%s", l);
                        break;
                    }
                    fclose(f);
                }
                SKILL_ADD("  %s — %s\n", e->d_name, first[0] ? first : "已有 skill");
            } else {
                SKILL_ADD("  %s — 未探测（/skill probe %s）\n", e->d_name, e->d_name);
            }
        }
        closedir(d);
    }
#undef SKILL_ADD
    return 0;
}

int skills_show(const char *name, char *out, size_t cap)
{
    char p[512];
    if (skill_path(name, p, sizeof(p)) != 0 || access(p, R_OK) != 0) {
        /* 内置命令（尤其 agentos）第一次 show 时先落盘，再读；否则用户看到的
         * 是“还没有 skill”，而 /skill show 本来就应当能读到命令总览。 */
        char msg[600] = "";
        if (skills_ensure(name, msg, sizeof(msg)) != 0 ||
            skill_path(name, p, sizeof(p)) != 0 || access(p, R_OK) != 0) {
            snprintf(out, cap, "还没有 %s 的 skill：先 /skill probe %s", name, name);
            return -1;
        }
        logline("skill: show 自动落盘 %s（%s）", name, msg);
    }
    FILE *f = fopen(p, "r");
    if (!f) { snprintf(out, cap, "读不了 %s", p); return -1; }
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return 0;
}
