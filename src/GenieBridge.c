// tmallgenie-bridge: headless HTTP bridge for sepnic/tmallgenie_open
//
// Purpose
// -------
// Run the tmallgenie_open SDK inside a single container without a sound card,
// and let Home Assistant inject text commands ("打开电热毯", "电热毯的温度调到三十")
// via a tiny HTTP API.  The SDK ships the text-recognition entry point
// GenieSdk_Callback_t.onTextRecognize(), which sends a TextRecognize event over
// the WebSocket to Alibaba's NLU; the cloud then executes the smart-home
// command against the member account bound to this virtual speaker.
//
// This program is NOT a device integration: no device list, no state readback.
// It only forwards natural-language commands.  Whether a command works depends
// on Alibaba's NLU and on the device's voice-command alias (see README).
//
// HTTP API (default :8080, override with GENIE_HTTP_PORT)
//   GET  /                 -> HTML dashboard: QR code + state + send form
//   GET  /qrcode           -> same HTML dashboard (alias)
//   GET  /qrcode.png       -> PNG QR image of the binding link
//   GET  /api/qrcode       -> JSON {qrcode, authorized, gateway_connected, ...}
//   GET  /bind             -> trigger QueryUserInfo (refresh QR), JSON result
//   GET  /health           -> JSON health/state
//   POST /say              -> {"text": "..."} -> onTextRecognize(text)
//   GET  /say?text=...     -> same, for quick curl testing (URL-encoded)
//
// Optional auth: set GENIE_BRIDGE_TOKEN; requests must then carry
// "X-Genie-Token: <token>" header or "?token=<token>" query param.
//
// Build: see CMakeLists.txt / Dockerfile.  Runtime deps: qrencode (QR PNG),
// ca-certificates.  No ALSA, no PortAudio, no Snowboy.

#define _GNU_SOURCE 1 // strcasestr, strdup
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ctype.h>

#include "osal/os_thread.h"
#include "cutils/log_helper.h"
#include "json/cJSON.h"

#include "GenieSdk.h"
#include "GenieVendor.h"

#define TAG "GenieBridge"

#define HTTP_BUF_MAX        (16 * 1024)
#define QRCODE_MAX          (2048)
#define TEXT_MAX            (512)
#define NLU_MAX             (4096)
#define DEFAULT_HTTP_PORT   8080
// Ring buffer of recent cloud replies. HA polls /api/reply every few seconds,
// so two replies can arrive between two polls; without history the second one
// would be swallowed by a single "seq changed" check.
#define REPLY_HISTORY_MAX   32
#define REPLY_OUT_MAX       16

// ---------------------------------------------------------------------------
// Shared state.  SDK callbacks run on SDK threads; HTTP handlers run on
// per-connection threads.  Everything mutable across threads is guarded.
// ---------------------------------------------------------------------------
static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_gateway_connected = false;
static bool g_account_authorized = false;
static bool g_sdk_active = false;
static char g_qrcode[QRCODE_MAX];
static char g_last_nlu[NLU_MAX];      // NLU listener result (usually empty on text-inject path)
static char g_last_asr[NLU_MAX];
static char g_last_reply[NLU_MAX];    // AliGenie.Speaker - Speak payload.text (cloud reply)
static char g_last_command[TEXT_MAX];// last text command injected by HA
static time_t g_last_nlu_time = 0;
static time_t g_last_reply_time = 0;
static time_t g_last_command_time = 0;
// Monotonic counter for every cloud Speak reply. Two consecutive commands can
// produce identical reply text (e.g. asking the time twice in the same minute);
// HA needs this to tell a *new* reply from a stale one instead of deduping by
// text. Resets on container restart, which is fine for polling consumers.
typedef struct {
    unsigned long seq;
    char text[NLU_MAX];
    time_t ts;
} ReplyRecord;
static unsigned long g_reply_seq = 0;
static ReplyRecord g_reply_history[REPLY_HISTORY_MAX];

static GenieSdk_Callback_t *g_sdk_callback = NULL;
static volatile sig_atomic_t g_stop = 0;
static int g_listen_fd = -1;

static const char *http_token(void)
{
    const char *t = getenv("GENIE_BRIDGE_TOKEN");
    return (t && t[0]) ? t : NULL;
}

// ---------------------------------------------------------------------------
// SDK listeners
// ---------------------------------------------------------------------------
static void on_command(Genie_Domain_t domain, Genie_Command_t command, const char *payload)
{
    (void)domain;
    if (payload == NULL) return;

    if (command == GENIE_COMMAND_Speak) {
        // Cloud reply text.  GenieSdk's NLU listener only fires when a
        // ListenResult command preceded it, which never happens on the
        // text-injection path, so we grab it directly from the command
        // listener instead.  payload = {"text": "...", "format": "mp3", ...}
        cJSON *root = cJSON_Parse(payload);
        if (root == NULL) return;
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
        if (text && text[0]) {
            pthread_mutex_lock(&g_state_lock);
            snprintf(g_last_reply, sizeof(g_last_reply), "%s", text);
            snprintf(g_last_nlu, sizeof(g_last_nlu), "%s", text);
            g_last_reply_time = time(NULL);
            g_last_nlu_time = g_last_reply_time;
            g_reply_seq++;
            ReplyRecord *rec = &g_reply_history[g_reply_seq % REPLY_HISTORY_MAX];
            rec->seq = g_reply_seq;
            snprintf(rec->text, sizeof(rec->text), "%s", text);
            rec->ts = g_last_reply_time;
            pthread_mutex_unlock(&g_state_lock);
            OS_LOGW(TAG, "CloudReply: %s", text);
        }
        cJSON_Delete(root);
    } else if (command == GENIE_COMMAND_GuestDeviceActivateResp ||
        command == GENIE_COMMAND_MemberDeviceActivateResp) {
        // Persist uuid/accessToken -> GenieAccount.json (must be a volume).
        cJSON *root = cJSON_Parse(payload);
        if (root == NULL) return;
        const char *uuid = cJSON_GetStringValue(cJSON_GetObjectItem(root, "uuid"));
        const char *token = cJSON_GetStringValue(cJSON_GetObjectItem(root, "accessToken"));
        if (uuid && token) {
            OS_LOGW(TAG, "activation resp (%s): uuid=%s",
                    command == GENIE_COMMAND_GuestDeviceActivateResp ? "guest" : "member", uuid);
            GnVendor_updateAccount(uuid, token);
        }
        cJSON_Delete(root);
    } else if (command == GENIE_COMMAND_UserInfoResp) {
        cJSON *root = cJSON_Parse(payload);
        if (root == NULL) return;
        const char *userType = cJSON_GetStringValue(cJSON_GetObjectItem(root, "userType"));
        const char *qrCode = cJSON_GetStringValue(cJSON_GetObjectItem(root, "qrCode"));
        pthread_mutex_lock(&g_state_lock);
        if (qrCode && qrCode[0]) {
            snprintf(g_qrcode, sizeof(g_qrcode), "%s", qrCode);
        } else if (userType && strcmp(userType, "guest") != 0) {
            // member => no QR needed anymore
            g_qrcode[0] = '\0';
        }
        pthread_mutex_unlock(&g_state_lock);
        OS_LOGW(TAG, "UserInfoResp: userType=%s qrCode=%s",
                userType ? userType : "(null)",
                (qrCode && qrCode[0]) ? qrCode : "(none)");
        if (qrCode && qrCode[0]) {
            OS_LOGW(TAG, "==== BIND THIS DEVICE ==== open http://<host>:<port>/qrcode "
                         "or scan QR generated from link: %s", qrCode);
        }
        cJSON_Delete(root);
    }
}

static void on_status(Genie_Status_t status)
{
    pthread_mutex_lock(&g_state_lock);
    switch (status) {
    case GENIE_STATUS_GatewayConnected:    g_gateway_connected = true;  break;
    case GENIE_STATUS_GatewayDisconnected: g_gateway_connected = false; break;
    case GENIE_STATUS_Authorized:          g_account_authorized = true;  break;
    case GENIE_STATUS_Unauthorized:        g_account_authorized = false; break;
    default: break;
    }
    pthread_mutex_unlock(&g_state_lock);
}

static void on_asr(const char *result)
{
    if (result == NULL) return;
    pthread_mutex_lock(&g_state_lock);
    snprintf(g_last_asr, sizeof(g_last_asr), "%s", result);
    pthread_mutex_unlock(&g_state_lock);
}

static void on_nlu(const char *result)
{
    if (result == NULL) return;
    pthread_mutex_lock(&g_state_lock);
    snprintf(g_last_nlu, sizeof(g_last_nlu), "%s", result);
    g_last_nlu_time = time(NULL);
    pthread_mutex_unlock(&g_state_lock);
    OS_LOGW(TAG, "NluResult: %s", result);
}

// Snapshot state into caller buffers (thread-safe).
static void state_snapshot(bool *gw, bool *auth, bool *active,
                           char *qr, size_t qr_len,
                           char *nlu, size_t nlu_len, time_t *nlu_time)
{
    pthread_mutex_lock(&g_state_lock);
    if (gw)   *gw = g_gateway_connected;
    if (auth) *auth = g_account_authorized;
    if (active) *active = g_sdk_active;
    if (qr && qr_len) snprintf(qr, qr_len, "%s", g_qrcode);
    if (nlu && nlu_len) snprintf(nlu, nlu_len, "%s", g_last_nlu);
    if (nlu_time) *nlu_time = g_last_nlu_time;
    pthread_mutex_unlock(&g_state_lock);
}

// Trigger QueryUserInfo to (re)obtain the QR binding link.
// Guarded by GenieSdk_OnQueryUserInfo() -> requires gateway connected.
static bool trigger_bind_request(void)
{
    if (g_sdk_callback == NULL || g_sdk_callback->onQueryUserInfo == NULL) return false;
    g_sdk_callback->onQueryUserInfo();
    return true;
}

// Background thread: wait until the gateway is up, then request user info once
// so that /qrcode works right after container start without manual /bind.
static void *boot_bind_thread(void *arg)
{
    (void)arg;
    for (int i = 0; i < 60 && !g_stop; i++) {
        bool gw = false;
        state_snapshot(&gw, NULL, NULL, NULL, 0, NULL, 0, NULL);
        if (gw) {
            sleep(1);
            trigger_bind_request();
            OS_LOGW(TAG, "boot: requested UserInfo for QR binding");
            break;
        }
        sleep(1);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Minimal HTTP helpers
// ---------------------------------------------------------------------------
static void json_escape(const char *src, char *dst, size_t dst_len)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 3 < dst_len; i++) {
        unsigned char c = (unsigned char)src[i];
        switch (c) {
        case '"':  dst[j++]='\\'; dst[j++]='"';  break;
        case '\\': dst[j++]='\\'; dst[j++]='\\'; break;
        case '\n': dst[j++]='\\'; dst[j++]='n';  break;
        case '\r': dst[j++]='\\'; dst[j++]='r';  break;
        case '\t': dst[j++]='\\'; dst[j++]='t';  break;
        default:
            if (c < 0x20) { j += snprintf(dst+j, dst_len-j, "\\u%04x", c); }
            else dst[j++] = c;
        }
    }
    if (dst_len) dst[j] = '\0';
}

static void html_escape(const char *src, char *dst, size_t dst_len)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 8 < dst_len; i++) {
        switch (src[i]) {
        case '&':  j += snprintf(dst+j, dst_len-j, "&amp;");  break;
        case '<':  j += snprintf(dst+j, dst_len-j, "&lt;");   break;
        case '>':  j += snprintf(dst+j, dst_len-j, "&gt;");   break;
        case '"':  j += snprintf(dst+j, dst_len-j, "&quot;"); break;
        case '\'': j += snprintf(dst+j, dst_len-j, "&#39;");  break;
        default: dst[j++] = src[i];
        }
    }
    if (dst_len) dst[j] = '\0';
}

static void url_decode(char *s)
{
    char *w = s;
    for (char *r = s; *r; r++, w++) {
        if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], 0 };
            *w = (char)strtol(hex, NULL, 16);
            r += 2;
        } else if (*r == '+') {
            *w = ' ';
        } else {
            *w = *r;
        }
    }
    *w = '\0';
}

static void send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) return;
        sent += (size_t)n;
    }
}

static void http_reply(int fd, int code, const char *reason,
                       const char *ctype, const char *body, size_t body_len)
{
    char header[1024];
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n"
        "\r\n", code, reason, ctype, body_len);
    send_all(fd, header, (size_t)n);
    if (body && body_len) send_all(fd, body, body_len);
}

static void http_json(int fd, int code, const char *reason, const char *json)
{
    http_reply(fd, code, reason, "application/json; charset=utf-8",
               json, strlen(json));
}

// Extract query-string value (URL-decoded) into out. Returns true if found.
static bool query_value(const char *path, const char *key, char *out, size_t out_len)
{
    const char *q = strchr(path, '?');
    if (!q) return false;
    q++;
    size_t klen = strlen(key);
    while (*q) {
        const char *end = strpbrk(q, "&#");
        size_t len = end ? (size_t)(end - q) : strlen(q);
        if (len > klen && strncmp(q, key, klen) == 0 && q[klen] == '=') {
            size_t vlen = len - klen - 1;
            if (vlen >= out_len) vlen = out_len - 1;
            memcpy(out, q + klen + 1, vlen);
            out[vlen] = '\0';
            url_decode(out);
            return true;
        }
        if (!end) break;
        q = end + 1;
    }
    return false;
}

static bool request_authorized(const char *path, const char *headers)
{
    const char *tok = http_token();
    if (!tok) return true;
    // header check (case-insensitive substring)
    char needle[256];
    snprintf(needle, sizeof(needle), "X-Genie-Token: %s", tok);
    if (headers && strcasestr(headers, needle)) return true;
    char qtok[256];
    if (query_value(path, "token", qtok, sizeof(qtok)) && strcmp(qtok, tok) == 0)
        return true;
    return false;
}

// ---------------------------------------------------------------------------
// QR PNG: serve a QR image generated from the binding link using the
// `qrencode` CLI installed in the runtime image.  execv (not system()) avoids
// shell quoting/injection issues with URLs containing '&' etc.
// ---------------------------------------------------------------------------
static bool make_qr_png(const char *link, char *out_path, size_t out_len)
{
    if (!link || !link[0]) return false;
    snprintf(out_path, out_len, "/tmp/genie_qr_%d.png", (int)getpid());
    unlink(out_path);

    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); dup2(devnull, STDERR_FILENO); }
        execlp("qrencode", "qrencode", "-o", out_path, "-s", "8", "-m", "2",
               "-l", "M", link, (char *)NULL);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return false;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void handle_qrcode_png(int fd)
{
    char qr[QRCODE_MAX];
    state_snapshot(NULL, NULL, NULL, qr, sizeof(qr), NULL, 0, NULL);
    if (!qr[0]) {
        trigger_bind_request();
        http_json(fd, 404, "Not Found",
                  "{\"error\":\"no qrcode yet; QR requested, retry in 2s\"}");
        return;
    }
    char path[128];
    if (!make_qr_png(qr, path, sizeof(path))) {
        http_json(fd, 500, "Internal Server Error",
                  "{\"error\":\"qrencode failed; is qrencode installed?\"}");
        return;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        http_json(fd, 500, "Internal Server Error", "{\"error\":\"read png failed\"}");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f); free(buf);
        http_json(fd, 500, "Internal Server Error", "{\"error\":\"read png failed\"}");
        return;
    }
    fclose(f);
    http_reply(fd, 200, "OK", "image/png", buf, (size_t)sz);
    free(buf);
    unlink(path);
}

// ---------------------------------------------------------------------------
// HTML dashboard: one link shows the QR, state, and a command test form.
// ---------------------------------------------------------------------------
static void handle_dashboard(int fd)
{
    bool gw = false, auth = false;
    char qr[QRCODE_MAX], nlu[NLU_MAX], qr_html[QRCODE_MAX * 2], nlu_html[NLU_MAX * 2];
    state_snapshot(&gw, &auth, NULL, qr, sizeof(qr), nlu, sizeof(nlu), NULL);
    html_escape(qr, qr_html, sizeof(qr_html));
    html_escape(nlu, nlu_html, sizeof(nlu_html));

    char html[16384];
    int n = snprintf(html, sizeof(html),
        "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
        "<meta http-equiv=\"refresh\" content=\"15\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>天猫精灵桥接 · 绑定与控制</title>"
        "<style>body{font-family:system-ui,'Microsoft YaHei',sans-serif;max-width:720px;"
        "margin:32px auto;padding:0 16px;color:#222;background:#f7f8fa}"
        ".card{background:#fff;border-radius:12px;padding:20px;margin:16px 0;"
        "box-shadow:0 2px 8px rgba(0,0,0,.06)}"
        "h1{font-size:20px}h2{font-size:16px;margin:0 0 12px}"
        ".ok{color:#0a7}.warn{color:#d70}.muted{color:#888;font-size:13px}"
        "img{display:block;margin:12px auto;border:1px solid #eee;border-radius:8px}"
        "code,a{word-break:break-all;font-size:13px}"
        "input,button{font-size:15px;padding:9px 12px;border-radius:8px;border:1px solid #ccc}"
        "input{width:70%%}button{background:#1677ff;color:#fff;border:0;cursor:pointer}"
        "pre{white-space:pre-wrap;background:#f3f4f6;padding:10px;border-radius:8px;font-size:13px}"
        "</style></head><body>"
        "<h1>天猫精灵桥接</h1>"
        "<div class=\"card\"><h2>状态</h2>"
        "<p>网关: <b class=\"%s\">%s</b> ｜ 账号: <b class=\"%s\">%s</b></p>"
        "<p class=\"muted\">账号为「访客」时仍无 IoT 权限，需扫码绑定为会员。"
        "绑定成功后本页二维码会自动消失。</p></div>",
        gw ? "ok" : "warn", gw ? "已连接" : "未连接",
        auth ? "ok" : "warn", auth ? "已授权" : "未授权");

    size_t used = (size_t)n;
    if (qr[0]) {
        used += snprintf(html + used, sizeof(html) - used,
            "<div class=\"card\"><h2>① 用天猫精灵 App 扫码绑定</h2>"
            "<img src=\"/qrcode.png\" alt=\"绑定二维码\" width=\"240\" height=\"240\">"
            "<p class=\"muted\">二维码内容（可复制后用其他工具生成）:</p>"
            "<code>%s</code>"
            "<p><a href=\"/bind\">刷新二维码</a></p></div>", qr_html);
    } else {
        used += snprintf(html + used, sizeof(html) - used,
            "<div class=\"card\"><h2>① 绑定</h2>"
            "<p class=\"muted\">%s</p><p><a href=\"/bind\">请求二维码</a></p></div>",
            auth ? "当前无待绑定二维码（可能已是会员）。" : "尚未获取到二维码，点击请求或等待自动重试。");
    }

    used += snprintf(html + used, sizeof(html) - used,
        "<div class=\"card\"><h2>② 发送语音口令（验证控制）</h2>"
        "<form method=\"GET\" action=\"/say\">"
        "<input name=\"text\" placeholder=\"例如：打开电热毯 / 电热毯的温度调到三十\" autofocus>"
        "<button type=\"submit\">发送</button></form>"
        "<p class=\"muted\">此文本框把文本当作「语音识别结果」注入 SDK，"
        "由阿里 NLU 解析后下发到你账号下的设备。仅自然语言口令，无状态回读。</p>"
        "<h2>最近 NLU 回复</h2><pre>%s</pre></div>"
        "<div class=\"card\"><h2>接口</h2><p class=\"muted\">"
        "GET /health ｜ GET /api/qrcode ｜ GET /qrcode.png ｜ GET /bind ｜ "
        "POST /say {\"text\":\"...\"} ｜ GET /say?text=...</p></div>"
        "</body></html>", nlu_html[0] ? nlu_html : "(暂无)");

    http_reply(fd, 200, "OK", "text/html; charset=utf-8", html, used);
}

static void handle_state_json(int fd, bool verbose)
{
    bool gw = false, auth = false, active = false;
    char qr[QRCODE_MAX], qr_esc[QRCODE_MAX * 2], nlu[NLU_MAX], nlu_esc[NLU_MAX * 2];
    time_t t = 0;
    state_snapshot(&gw, &auth, &active, qr, sizeof(qr), nlu, sizeof(nlu), &t);
    json_escape(qr, qr_esc, sizeof(qr_esc));
    json_escape(nlu, nlu_esc, sizeof(nlu_esc));

    char body[24576];
    int n;
    if (verbose) {
        n = snprintf(body, sizeof(body),
            "{\"ok\":true,\"gateway_connected\":%s,\"account_authorized\":%s,"
            "\"sdk_active\":%s,\"qrcode\":\"%s\",\"last_nlu\":\"%s\","
            "\"last_nlu_age_sec\":%ld,\"last_asr\":\"%s\"}",
            gw ? "true" : "false", auth ? "true" : "false", active ? "true" : "false",
            qr_esc, nlu_esc, (long)(t ? time(NULL) - t : -1), nlu_esc);
    } else {
        n = snprintf(body, sizeof(body),
            "{\"ok\":true,\"gateway_connected\":%s,\"account_authorized\":%s,"
            "\"sdk_active\":%s,\"qrcode\":\"%s\"}",
            gw ? "true" : "false", auth ? "true" : "false",
            active ? "true" : "false", qr_esc);
    }
    (void)n;
    http_json(fd, 200, "OK", body);
}

// GET /api/reply -> machine-readable cloud reply, for HA REST sensor polling.
static void handle_reply_json(int fd)
{
    bool gw = false, auth = false;
    char cmd[TEXT_MAX], cmd_esc[TEXT_MAX * 2];
    char reply[NLU_MAX], reply_esc[NLU_MAX * 2];
    time_t cmd_t = 0, reply_t = 0;
    unsigned long seq = 0;
    ReplyRecord snap[REPLY_OUT_MAX];
    int snap_n = 0;

    pthread_mutex_lock(&g_state_lock);
    gw = g_gateway_connected;
    auth = g_account_authorized;
    snprintf(cmd, sizeof(cmd), "%s", g_last_command);
    snprintf(reply, sizeof(reply), "%s", g_last_reply);
    cmd_t = g_last_command_time;
    reply_t = g_last_reply_time;
    seq = g_reply_seq;
    // Oldest->newest, at most REPLY_OUT_MAX entries still present in the ring.
    unsigned long first = (seq > REPLY_OUT_MAX) ? seq - REPLY_OUT_MAX + 1 : 1;
    for (unsigned long s = first; s <= seq && snap_n < REPLY_OUT_MAX; s++) {
        ReplyRecord *r = &g_reply_history[s % REPLY_HISTORY_MAX];
        if (r->seq == s) snap[snap_n++] = *r;
    }
    pthread_mutex_unlock(&g_state_lock);

    json_escape(cmd, cmd_esc, sizeof(cmd_esc));
    json_escape(reply, reply_esc, sizeof(reply_esc));

    // Headroom for the scalar fields plus every escaped history entry.
    size_t cap = NLU_MAX * 2 + TEXT_MAX * 2 + 2048
               + (size_t)REPLY_OUT_MAX * (NLU_MAX * 2 + 256);
    char *body = malloc(cap);
    if (!body) {
        http_json(fd, 500, "Internal Server Error",
                  "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    int n = snprintf(body, cap,
        "{\"ok\":true,\"last_command\":\"%s\",\"last_reply\":\"%s\","
        "\"command_age_sec\":%ld,\"reply_age_sec\":%ld,\"reply_seq\":%lu,"
        "\"gateway_connected\":%s,\"account_authorized\":%s",
        cmd_esc, reply_esc,
        (long)(cmd_t ? time(NULL) - cmd_t : -1),
        (long)(reply_t ? time(NULL) - reply_t : -1),
        seq,
        gw ? "true" : "false", auth ? "true" : "false");
    size_t used = (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
    used += snprintf(body + used, cap - used, ",\"replies\":[");
    for (int i = 0; i < snap_n; i++) {
        char esc[NLU_MAX * 2];
        json_escape(snap[i].text, esc, sizeof(esc));
        used += snprintf(body + used, cap - used,
            "%s{\"seq\":%lu,\"text\":\"%s\",\"ts\":%ld}",
            i ? "," : "", snap[i].seq, esc, (long)snap[i].ts);
        if (used >= cap) { used = cap - 1; break; }
    }
    snprintf(body + used, cap - used, "]}");
    http_json(fd, 200, "OK", body);
    free(body);
}

// POST /say {"text":"..."}  or  GET /say?text=...
static void handle_say(int fd, const char *text)
{
    char resp[2048], esc[TEXT_MAX * 2];
    if (!text || !text[0]) {
        http_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"missing text\"}");
        return;
    }
    if (strlen(text) > TEXT_MAX) {
        http_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"text too long\"}");
        return;
    }
    bool gw = false, auth = false;
    state_snapshot(&gw, &auth, NULL, NULL, 0, NULL, 0, NULL);
    if (!g_sdk_callback || !g_sdk_callback->onTextRecognize) {
        http_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"sdk not ready\"}");
        return;
    }
    // Only the gateway is a hard requirement.  GnService_Init() sets
    // isAccountAuthorized=true directly when persisted credentials exist,
    // WITHOUT notifying status listeners, so `auth` may be false here even
    // though the SDK is authorised.  GnCallback_OnTextRecognize() does the
    // authoritative account check internally and silently ignores the event
    // if truly unauthorised.
    if (!gw) {
        http_json(fd, 503, "Service Unavailable",
            "{\"ok\":false,\"error\":\"gateway not connected; check /health\"}");
        return;
    }

    OS_LOGW(TAG, "inject text: %s", text);
    pthread_mutex_lock(&g_state_lock);
    snprintf(g_last_command, sizeof(g_last_command), "%s", text);
    g_last_command_time = time(NULL);
    pthread_mutex_unlock(&g_state_lock);
    g_sdk_callback->onTextRecognize(text);
    json_escape(text, esc, sizeof(esc));
    snprintf(resp, sizeof(resp),
        "{\"ok\":true,\"accepted\":true,\"text\":\"%s\",\"account_authorized\":%s,\"note\":"
        "\"forwarded to Alibaba NLU; no device state readback available\"}",
        esc, auth ? "true" : "false");
    http_json(fd, 202, "Accepted", resp);
}

// ---------------------------------------------------------------------------
// Request parsing / dispatch
// ---------------------------------------------------------------------------
static void handle_connection(int fd)
{
    char *buf = (char *)malloc(HTTP_BUF_MAX);
    if (!buf) { close(fd); return; }
    size_t used = 0;
    // Read until headers complete and Content-Length body fully arrived.
    char *header_end = NULL;
    long content_len = 0;
    for (int pass = 0; pass < 32; pass++) {
        ssize_t r = recv(fd, buf + used, HTTP_BUF_MAX - 1 - used, 0);
        if (r <= 0) break;
        used += (size_t)r;
        buf[used] = '\0';
        if (!header_end) {
            header_end = strstr(buf, "\r\n\r\n");
            if (header_end) {
                char *cl = strcasestr(buf, "Content-Length:");
                if (cl && cl < header_end) content_len = strtol(cl + 15, NULL, 10);
                if (content_len < 0 || content_len > HTTP_BUF_MAX) content_len = 0;
            }
        }
        if (header_end) {
            size_t body_off = (size_t)(header_end + 4 - buf);
            if (used >= body_off + (size_t)content_len) break;
        }
    }
    if (!header_end) { free(buf); close(fd); return; }
    *header_end = '\0'; // headers only in `buf`
    char *body = header_end + 4;

    char method[16] = {0}, path[2048] = {0};
    if (sscanf(buf, "%15s %2047s", method, path) != 2) {
        free(buf); close(fd); return;
    }
    // Separate path from query for routing.
    char path_only[2048];
    snprintf(path_only, sizeof(path_only), "%s", path);
    char *q = strchr(path_only, '?');
    if (q) *q = '\0';

    if (!request_authorized(path, buf)) {
        http_json(fd, 401, "Unauthorized", "{\"ok\":false,\"error\":\"bad token\"}");
        free(buf); close(fd); return;
    }

    OS_LOGD(TAG, "%s %s", method, path);

    if (strcmp(method, "GET") == 0 && (strcmp(path_only, "/") == 0 ||
                                       strcmp(path_only, "/qrcode") == 0)) {
        handle_dashboard(fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path_only, "/qrcode.png") == 0) {
        handle_qrcode_png(fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path_only, "/api/reply") == 0) {
        handle_reply_json(fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(path_only, "/api/qrcode") == 0) {
        handle_state_json(fd, true);
    } else if (strcmp(method, "GET") == 0 && strcmp(path_only, "/health") == 0) {
        handle_state_json(fd, false);
    } else if (strcmp(method, "GET") == 0 && strcmp(path_only, "/bind") == 0) {
        bool ok = trigger_bind_request();
        http_json(fd, ok ? 202 : 503, ok ? "Accepted" : "Service Unavailable",
            ok ? "{\"ok\":true,\"note\":\"QueryUserInfo sent; poll /api/qrcode in 1-2s\"}"
               : "{\"ok\":false,\"error\":\"sdk not ready\"}");
    } else if (strcmp(method, "POST") == 0 && strcmp(path_only, "/say") == 0) {
        char *text = NULL;
        cJSON *root = cJSON_Parse(body);
        if (root != NULL) {
            const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
            if (v) text = strdup(v);
            cJSON_Delete(root);
        }
        handle_say(fd, text);
        if (text) free(text);
    } else if (strcmp(method, "GET") == 0 && strcmp(path_only, "/say") == 0) {
        char text[TEXT_MAX * 2];
        if (query_value(path, "text", text, sizeof(text)))
            handle_say(fd, text);
        else
            http_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"missing text\"}");
    } else {
        http_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"unknown route\"}");
    }

    free(buf);
    close(fd);
}

static void *conn_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    handle_connection(fd);
    return NULL;
}

static void *http_server_thread(void *arg)
{
    (void)arg;
    int port = DEFAULT_HTTP_PORT;
    const char *p = getenv("GENIE_HTTP_PORT");
    if (p && p[0]) port = atoi(p);
    if (port <= 0 || port > 65535) port = DEFAULT_HTTP_PORT;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { OS_LOGE(TAG, "socket failed: %s", strerror(errno)); return NULL; }
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        OS_LOGE(TAG, "bind :%d failed: %s", port, strerror(errno));
        close(fd); return NULL;
    }
    if (listen(fd, 16) < 0) {
        OS_LOGE(TAG, "listen failed: %s", strerror(errno));
        close(fd); return NULL;
    }
    g_listen_fd = fd;
    OS_LOGW(TAG, "HTTP bridge listening on 0.0.0.0:%d", port);
    OS_LOGW(TAG, "Open http://<host>:%d/qrcode to get the binding QR", port);

    while (!g_stop) {
        struct sockaddr_in cli;
        socklen_t len = sizeof(cli);
        int c = accept(fd, (struct sockaddr *)&cli, &len);
        if (c < 0) {
            if (errno == EINTR) continue;
            if (g_stop) break;
            OS_LOGE(TAG, "accept failed: %s", strerror(errno));
            continue;
        }
        pthread_t tid;
        if (pthread_create(&tid, NULL, conn_thread, (void *)(intptr_t)c) == 0)
            pthread_detach(tid);
        else
            close(c);
    }
    close(fd);
    g_listen_fd = -1;
    return NULL;
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    if (g_listen_fd >= 0) {
        shutdown(g_listen_fd, SHUT_RDWR);
        close(g_listen_fd);
        g_listen_fd = -1;
    }
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (!GnVendor_init()) {
        OS_LOGE(TAG, "GnVendor_init failed");
        return -1;
    }

    GnVendor_Wrapper_t adapter = {
        .bizType = GnVendor_bizType,
        .bizGroup = GnVendor_bizGroup,
        .bizSecret = GnVendor_bizSecret,
        .caCert = GnVendor_caCert,
        .macAddr = GnVendor_macAddr,
        .uuid = GnVendor_uuid,
        .accessToken = GnVendor_accessToken,
        .pcmOutOpen = GnVendor_pcmOutOpen,
        .pcmOutWrite = GnVendor_pcmOutWrite,
        .pcmOutClose = GnVendor_pcmOutClose,
        .pcmInOpen = GnVendor_pcmInOpen,
        .pcmInRead = GnVendor_pcmInRead,
        .pcmInClose = GnVendor_pcmInClose,
        .setSpeakerVolume = GnVendor_setSpeakerVolume,
        .getSpeakerVolume = GnVendor_getSpeakerVolume,
        .setSpeakerMuted = GnVendor_setSpeakerMuted,
        .getSpeakerMuted = GnVendor_getSpeakerMuted,
    };

    // GnService_Init() sets isAccountAuthorized=true from persisted
    // credentials but does NOT emit GENIE_STATUS_Authorized, so seed our
    // state from the credentials themselves (status listener alone would
    // report false after every restart).
    const char *boot_uuid = GnVendor_uuid();
    const char *boot_token = GnVendor_accessToken();
    if (boot_uuid && boot_token) {
        pthread_mutex_lock(&g_state_lock);
        g_account_authorized = true;
        pthread_mutex_unlock(&g_state_lock);
        OS_LOGW(TAG, "resuming with persisted credentials (uuid=%s)", boot_uuid);
    }

    if (!GenieSdk_Init(&adapter)) {
        OS_LOGE(TAG, "GenieSdk_Init failed");
        return -1;
    }
    if (!GenieSdk_Get_Callback(&g_sdk_callback)) {
        OS_LOGE(TAG, "GenieSdk_Get_Callback failed");
        return -1;
    }
    GenieSdk_Register_CommandListener(on_command);
    GenieSdk_Register_StatusListener(on_status);
    GenieSdk_Register_AsrResultListener(on_asr);
    GenieSdk_Register_NluResultListener(on_nlu);

    if (!GenieSdk_Start()) {
        OS_LOGE(TAG, "GenieSdk_Start failed");
        return -1;
    }
    pthread_mutex_lock(&g_state_lock);
    g_sdk_active = true;
    pthread_mutex_unlock(&g_state_lock);

    // Upstream GenieMain.c does exactly this: Start() only starts the looper;
    // the network-connected event must be injected manually to open the
    // WebSocket gateway.
    g_sdk_callback->onNetworkConnected();

    pthread_t http_tid, boot_tid;
    pthread_create(&http_tid, NULL, http_server_thread, NULL);
    pthread_create(&boot_tid, NULL, boot_bind_thread, NULL);
    pthread_detach(boot_tid);

    while (!g_stop)
        sleep(1);

    OS_LOGW(TAG, "shutting down");
    GenieSdk_Stop();
    GenieSdk_Unregister_CommandListener(on_command);
    GenieSdk_Unregister_StatusListener(on_status);
    GenieSdk_Unregister_AsrResultListener(on_asr);
    GenieSdk_Unregister_NluResultListener(on_nlu);
    return 0;
}
