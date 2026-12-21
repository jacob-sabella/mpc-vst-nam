/* t3k.cpp -- Tone3000 client inside nam_vst.so (see t3k.h).
 *
 * libcurl is dlopen'd (the device's libcurl.so.4), so the plugin still loads -- with the TONE3000
 * tab reporting "no network library" -- on a system without it, and the build needs no curl
 * headers. Option numbers are curl's stable ABI values (curl/curl.h).
 *
 * Sign-in: OAuth device authorization (RFC 8628). A request from the TONE3000 tab while signed
 * out makes the worker fetch a user code; the tab shows "tone3000.com/activate" and the code, the
 * user enters it on any phone or computer, and the worker polls /oauth/token until it is approved.
 * Nothing has to reach the MPC over the LAN, so browsers that insist on https work (issue #5: the
 * old PKCE redirect back to http://<lan-ip>:8090/callback failed with ERR_SSL_PROTOCOL_ERROR).
 * The page on LAN port 8090 is kept as a shortcut: it shows the same code and a one-tap link. It
 * answers http:// and https:// on the same port (the first byte tells them apart); https uses the
 * device's libssl and a self-signed certificate made once with its openssl, so a browser warns and
 * the user clicks through. With MPC Gateway installed the page is also at https://<device>/nam/,
 * behind the gateway's password and certificate (a routes.d file written at start).
 * Tokens persist in /storage/nam-tone3000/tokens.json and are refreshed (rotating refresh token)
 * before API calls.
 *
 * Threads: one worker (API calls, downloads) and one tiny HTTP server, both process-wide and
 * refcounted by start()/stop(). Every blocking call has a timeout or checks g_run, so stop() --
 * called from effClose on MPC's UI thread -- returns within ~a second.
 */
#include "t3k.h"
#include "json.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace t3k {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

constexpr const char *API = "https://www.tone3000.com/api/v1";
constexpr const char *CONF_DIR = "/storage/nam-tone3000";
/* Publishable OAuth client id of this app's Tone3000 registration. Public by design (PKCE public
 * client, no client secret); {"client_id": ...} in <CONF_DIR>/config.json overrides it. */
constexpr const char *DEFAULT_CLIENT_ID = "t3k_pub_Yr1pHJdrZ65EglSR4mIf70WJ5wcazzjE";
constexpr int LOGIN_PORT = 8090;
constexpr const char *GATEWAY_DIR = "/data/mpc-addins/gateway";   /* MPC Gateway addin, if installed */

/* ---------------- libcurl, loaded at runtime ---------------- */
enum {
    OPT_WRITEDATA = 10001, OPT_URL = 10002, OPT_WRITEFUNCTION = 20011, OPT_TIMEOUT = 13,
    OPT_LOW_SPEED_LIMIT = 19, OPT_LOW_SPEED_TIME = 20, OPT_POSTFIELDS = 10015, OPT_USERAGENT = 10018,
    OPT_HTTPHEADER = 10023, OPT_NOPROGRESS = 43, OPT_POST = 47, OPT_FOLLOWLOCATION = 52,
    OPT_POSTFIELDSIZE = 60, OPT_SSL_VERIFYPEER = 64, OPT_CAINFO = 10065, OPT_CONNECTTIMEOUT = 78,
    OPT_HTTPGET = 80, OPT_SSL_VERIFYHOST = 81, OPT_XFERINFOFUNCTION = 20219,
    INFO_RESPONSE_CODE = 0x200002,
};
struct curl_slist { char *data; curl_slist *next; };
struct Curl {
    void *h = nullptr;
    void *(*easy_init)() = nullptr;
    int (*easy_setopt)(void *, int, ...) = nullptr;
    int (*easy_perform)(void *) = nullptr;
    int (*easy_getinfo)(void *, int, ...) = nullptr;
    void (*easy_cleanup)(void *) = nullptr;
    curl_slist *(*slist_append)(curl_slist *, const char *) = nullptr;
    void (*slist_free_all)(curl_slist *) = nullptr;
    int (*global_init)(long) = nullptr;
    bool ok() const { return easy_init && easy_setopt && easy_perform && easy_getinfo && easy_cleanup && slist_append && slist_free_all; }
} C;
bool load_curl() {
    if (C.ok()) return true;
    for (const char *name : {"libcurl.so.4", "libcurl.so", "libcurl-gnutls.so.4"})
        if ((C.h = dlopen(name, RTLD_NOW | RTLD_LOCAL))) break;
    if (!C.h) return false;
    C.easy_init = (void *(*)())dlsym(C.h, "curl_easy_init");
    C.easy_setopt = (int (*)(void *, int, ...))dlsym(C.h, "curl_easy_setopt");
    C.easy_perform = (int (*)(void *))dlsym(C.h, "curl_easy_perform");
    C.easy_getinfo = (int (*)(void *, int, ...))dlsym(C.h, "curl_easy_getinfo");
    C.easy_cleanup = (void (*)(void *))dlsym(C.h, "curl_easy_cleanup");
    C.slist_append = (curl_slist * (*)(curl_slist *, const char *)) dlsym(C.h, "curl_slist_append");
    C.slist_free_all = (void (*)(curl_slist *))dlsym(C.h, "curl_slist_free_all");
    C.global_init = (int (*)(long))dlsym(C.h, "curl_global_init");
    if (C.global_init) C.global_init(3 /* CURL_GLOBAL_ALL */);
    return C.ok();
}

std::atomic<bool> g_run{false};

size_t write_string(char *p, size_t sz, size_t n, void *ud) { ((std::string *)ud)->append(p, sz * n); return sz * n; }
size_t write_file(char *p, size_t sz, size_t n, void *ud) { return fwrite(p, 1, sz * n, (FILE *)ud); }
int abort_on_stop(void *, long long, long long, long long, long long) { return g_run.load() ? 0 : 1; }

/* GET (body empty) or form POST. Returns the HTTP status, or -1 on a transport failure. When `to`
 * is set the body streams into that file instead of `out`. */
long http(const std::string &url, const std::string *post_body, const std::string &bearer, std::string *out, FILE *to = nullptr,
          long timeout_s = 20) {
    void *c = C.easy_init();
    if (!c) return -1;
    curl_slist *hdr = nullptr;
    std::string auth;
    if (!bearer.empty()) { auth = "Authorization: Bearer " + bearer; hdr = C.slist_append(hdr, auth.c_str()); }
    C.easy_setopt(c, OPT_URL, url.c_str());
    if (to) { C.easy_setopt(c, OPT_WRITEFUNCTION, write_file); C.easy_setopt(c, OPT_WRITEDATA, to); }
    else { C.easy_setopt(c, OPT_WRITEFUNCTION, write_string); C.easy_setopt(c, OPT_WRITEDATA, out); }
    C.easy_setopt(c, OPT_USERAGENT, "nam-vst-t3k/1.0");
    C.easy_setopt(c, OPT_FOLLOWLOCATION, 1L);
    C.easy_setopt(c, OPT_CONNECTTIMEOUT, 10L);
    C.easy_setopt(c, OPT_TIMEOUT, timeout_s);
    C.easy_setopt(c, OPT_LOW_SPEED_LIMIT, 256L);   /* stalled for 20s -> give up instead of waiting out the timeout */
    C.easy_setopt(c, OPT_LOW_SPEED_TIME, 20L);
    C.easy_setopt(c, OPT_NOPROGRESS, 0L);
    C.easy_setopt(c, OPT_XFERINFOFUNCTION, abort_on_stop);
    C.easy_setopt(c, OPT_SSL_VERIFYPEER, 1L);
    C.easy_setopt(c, OPT_SSL_VERIFYHOST, 2L);
    C.easy_setopt(c, OPT_CAINFO, "/etc/ssl/certs/ca-certificates.crt");
    if (hdr) C.easy_setopt(c, OPT_HTTPHEADER, hdr);
    if (post_body) {
        C.easy_setopt(c, OPT_POST, 1L);
        C.easy_setopt(c, OPT_POSTFIELDS, post_body->c_str());
        C.easy_setopt(c, OPT_POSTFIELDSIZE, (long)post_body->size());
    } else C.easy_setopt(c, OPT_HTTPGET, 1L);
    long code = -1;
    if (C.easy_perform(c) == 0) C.easy_getinfo(c, INFO_RESPONSE_CODE, &code);
    C.easy_cleanup(c);
    if (hdr) C.slist_free_all(hdr);
    return code;
}

std::string urlenc(const std::string &s) {
    static const char *hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char ch : s) {
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') o += (char)ch;
        else { o += '%'; o += hex[ch >> 4]; o += hex[ch & 15]; }
    }
    return o;
}
std::string html_esc(const std::string &s) {
    std::string o;
    for (char ch : s) o += ch == '<' ? "&lt;" : ch == '>' ? "&gt;" : ch == '&' ? "&amp;" : ch == '"' ? "&quot;" : std::string(1, ch);
    return o;
}
/* Percent-encode a query-parameter value (make names carry spaces, e.g. "Mesa Boogie"). */
std::string url_enc(const std::string &s) {
    static const char *hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}
std::string read_file(const std::string &p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    if (f) ss << f.rdbuf();
    return ss.str();
}
void write_file_atomic(const std::string &p, const std::string &data) {
    std::string tmp = p + ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return; f << data; }
    std::rename(tmp.c_str(), p.c_str());
}

/* ---------------- shared state ---------------- */
struct Job { long long seq; const void *owner; bool download; int sort, page, page_size; long long tone_id; std::string name, dir; Filters filt; };

std::mutex g_mtx;               /* guards everything below */
std::condition_variable g_cv;
int g_refs = 0;
std::thread g_worker, g_server;
std::deque<Job> g_jobs;
long long g_last_seq = 0;
Status g_status;
std::map<long long, Results> g_results;   /* last few answers, keyed by request seq */
std::string g_client_id, g_access, g_refresh;
long long g_expires_at = 0;
/* Device sign-in. Runs only after a request from the tab found us signed out, and a code that
 * expires is replaced at most DEV_RENEWALS times before the tab has to ask again, so an MPC left
 * signed out with the plugin loaded doesn't poll Tone3000 forever. */
constexpr int DEV_RENEWALS = 2;
bool g_dev_active = false;
std::string g_dev_code;          /* device_code; "" = none yet */
long long g_dev_expires = 0, g_dev_next = 0;
int g_dev_interval = 5, g_dev_renewals = 0;

std::string tokens_path() { return std::string(CONF_DIR) + "/tokens.json"; }

std::string lan_ip() {
    std::string ip = "127.0.0.1";
    ifaddrs *ifs = nullptr;
    if (getifaddrs(&ifs) != 0) return ip;
    for (ifaddrs *i = ifs; i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP) && !(i->ifa_flags & IFF_LOOPBACK)) {
            char b[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &((sockaddr_in *)i->ifa_addr)->sin_addr, b, sizeof b);
            ip = b;
            break;
        }
    freeifaddrs(ifs);
    return ip;
}

void load_config_locked() {
    mkdir(CONF_DIR, 0755);
    g_client_id = DEFAULT_CLIENT_ID;
    try {
        std::string id = json::parse(read_file(std::string(CONF_DIR) + "/config.json")).value("client_id", std::string());
        if (!id.empty()) g_client_id = id;
    } catch (...) {}
    try {
        auto j = json::parse(read_file(tokens_path()));
        g_access = j.value("access_token", std::string());
        g_refresh = j.value("refresh_token", std::string());
        g_expires_at = j.value("expires_at", 0LL);
    } catch (...) {}
    g_status.signed_in = !g_access.empty() || !g_refresh.empty();
    g_status.login_url = "http://" + lan_ip() + ":" + std::to_string(LOGIN_PORT);
}
void save_tokens_locked() {
    write_file_atomic(tokens_path(), json({{"access_token", g_access}, {"refresh_token", g_refresh}, {"expires_at", g_expires_at}}).dump() + "\n");
}
/* POST /oauth/token and adopt the answer. Called without g_mtx held (network). Returns 200 on
 * success, else the HTTP status (-1 = transport failure, -2 = unusable reply). */
long token_request(const std::string &body, std::string *error = nullptr) {
    std::string resp;
    long code = http(std::string(API) + "/oauth/token", &body, "", &resp);
    if (code != 200) {
        if (error) try { *error = json::parse(resp).value("error", std::string()); } catch (...) {}
        return code;
    }
    try {
        auto j = json::parse(resp);
        std::string at = j.value("access_token", std::string());
        if (at.empty()) return -2;
        std::lock_guard<std::mutex> lk(g_mtx);
        g_access = at;
        std::string rt = j.value("refresh_token", std::string());
        if (!rt.empty()) g_refresh = rt;
        g_expires_at = (long long)time(nullptr) + j.value("expires_in", 3600LL) - 30;
        g_status.signed_in = true;
        g_dev_active = false; g_dev_code.clear(); g_status.user_code.clear(); g_status.verify_url.clear();
        g_status.signin_note.clear();
        save_tokens_locked();
        return 200;
    } catch (...) { return -2; }
}
/* A usable access token, refreshing it first if it is about to expire. "" with *err = 0 means
 * signed out; with *err != 0 the refresh couldn't reach Tone3000 and the login is kept for later. */
std::string access_token(long *err) {
    *err = 0;
    std::string rt, cid;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (!g_access.empty() && g_expires_at - (long long)time(nullptr) > 30) return g_access;
        rt = g_refresh; cid = g_client_id;
    }
    if (rt.empty()) { std::lock_guard<std::mutex> lk(g_mtx); g_status.signed_in = false; return std::string(); }
    long code = token_request("grant_type=refresh_token&refresh_token=" + urlenc(rt) + "&client_id=" + urlenc(cid));
    std::lock_guard<std::mutex> lk(g_mtx);
    if (code == 200) return g_access;
    if (code == 400 || code == 401) {   /* refresh token rejected: a real sign-out */
        if (rt == g_refresh) { g_access.clear(); g_refresh.clear(); g_expires_at = 0; save_tokens_locked(); }
        g_status.signed_in = false;
        return std::string();
    }
    *err = code;
    return std::string();
}

/* Start (or restart, after it ran out) the device sign-in. Caller holds g_mtx. */
void want_signin_locked() {
    if (g_status.signed_in || (g_dev_active && g_dev_renewals == 0)) return;
    if (!g_dev_active) { g_dev_code.clear(); g_dev_next = 0; g_status.signin_note.clear(); }
    g_dev_active = true;
    g_dev_renewals = 0;
    g_cv.notify_all();
}

void set_status(long long seq, const std::string &state, const std::string &msg) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_status.seq = seq; g_status.state = state; g_status.message = msg;
}
std::string http_error(long code) {
    if (code == 401) return "sign in again";
    if (code == 429) return "rate limited, wait a minute";
    if (code <= 0) return "no network";
    return "HTTP " + std::to_string(code);
}

/* File-name-safe: letters, digits, space, - _ ( ) . & ' kept; everything else dropped. */
std::string safe_name(const std::string &in, bool spaces_to_underscore) {
    std::string o;
    for (unsigned char ch : in)
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '(' || ch == ')' || ch == '&' || ch == '\'' || ch == ' ' || (ch == '.' && !o.empty()))
            if (!(ch == ' ' && (o.empty() || o.back() == ' ' || o.back() == '_'))) o += (spaces_to_underscore && ch == ' ') ? '_' : (char)ch;
    while (!o.empty() && (o.back() == ' ' || o.back() == '.')) o.pop_back();
    if (o.size() > 80) o.resize(80);
    return o.empty() ? std::string("model") : o;
}

void do_search(const Job &jb) {
    set_status(jb.seq, "searching", "");
    long terr;
    std::string tok = access_token(&terr);
    if (tok.empty()) {   /* idle + signed out: status shows the sign-in code */
        if (!terr) { std::lock_guard<std::mutex> lk(g_mtx); want_signin_locked(); }
        set_status(jb.seq, terr ? "error" : "idle", terr ? http_error(terr) : "");
        return;
    }
    std::string url = std::string(API) + (jb.sort == 3 ? "/tones/favorited?" : "/tones/search?format=nam&sort=" +
                      std::string(jb.sort == 1 ? "newest" : jb.sort == 2 ? "downloads-all-time" : "trending") + "&") +
                      "page=" + std::to_string(jb.page < 1 ? 1 : jb.page) + "&page_size=" + std::to_string(jb.page_size);
    /* Filters apply to /tones/search only; /tones/favorited takes none. */
    if (jb.sort != 3) {
        const Filters &f = jb.filt;
        if (!f.gears.empty())      url += "&gears=" + f.gears;
        if (!f.sizes.empty())      url += "&sizes=" + f.sizes;
        if (f.architecture)        url += "&architecture=" + std::to_string(f.architecture);
        if (f.calibrated)          url += "&calibrated=true";
        if (f.verified)            url += "&verified=true";
        if (!f.make.empty())       url += "&makes=" + url_enc(f.make);
    }
    std::string resp;
    long code = http(url, nullptr, tok, &resp);
    Results r;
    r.seq = jb.seq;
    if (code == 200) {
        try {
            auto j = json::parse(resp);
            r.total_pages = std::max(1, j.value("total_pages", 1));
            if (j.contains("data") && j["data"].is_array())
                for (auto &it : j["data"]) {
                    if ((int)r.items.size() >= jb.page_size) break;
                    r.items.push_back({it.value("id", 0LL), it.value("title", std::string())});
                }
        } catch (...) { code = -2; }
    }
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_results[jb.seq] = r;
        while (g_results.size() > 16) g_results.erase(g_results.begin());
    }
    if (code == 401) { std::lock_guard<std::mutex> lk(g_mtx); g_access.clear(); g_expires_at = 0; }
    set_status(jb.seq, code == 200 ? "idle" : "error", code == 200 ? "" : code == -2 ? "bad reply from Tone3000" : http_error(code));
}

/* sizes is the hyphen-joined list sent to /tones/search, e.g. "lite-feather-nano". */
bool size_listed(const std::string &sizes, const std::string &size) {
    if (size.empty()) return false;
    size_t p = 0;
    while (p <= sizes.size()) {
        size_t e = sizes.find('-', p);
        if (e == std::string::npos) e = sizes.size();
        if (sizes.compare(p, e - p, size) == 0) return true;
        p = e + 1;
    }
    return false;
}

void do_download(const Job &jb) {
    set_status(jb.seq, "downloading", "");
    long terr;
    std::string tok = access_token(&terr);
    if (tok.empty()) {
        if (!terr) { std::lock_guard<std::mutex> lk(g_mtx); want_signin_locked(); }
        set_status(jb.seq, "error", terr ? http_error(terr) : "sign in first");
        return;
    }
    /* Without architecture, /models returns A1 + custom only, so a tone found under the A2 filters
     * would download its heavy A1 captures. It has no sizes parameter either; A2 captures come back
     * with size null (one slimmable file, run at QUALITY's size), so only an explicit size is checked. */
    std::string url = std::string(API) + "/models?tone_id=" + std::to_string(jb.tone_id) + "&page_size=300";
    if (jb.filt.architecture) url += "&architecture=" + std::to_string(jb.filt.architecture);
    std::string resp;
    long code = http(url, nullptr, tok, &resp);
    if (code != 200) { set_status(jb.seq, "error", "fetch models: " + http_error(code)); return; }
    json all, data = json::array();
    try { all = json::parse(resp).value("data", json::array()); } catch (...) {}
    if (!all.is_array() || all.empty()) { set_status(jb.seq, "error", "no captures in this tone"); return; }
    for (auto &m : all) {
        std::string size = m.contains("size") && m["size"].is_string() ? m["size"].get<std::string>() : "";
        if (jb.filt.sizes.empty() || size.empty() || size_listed(jb.filt.sizes, size)) data.push_back(m);
    }
    if (data.empty()) { set_status(jb.seq, "error", "no captures fit ARCH"); return; }
    /* A pack gets its own folder (BROWSE shows it as one row); a single capture lands loose. */
    std::string pack = data.size() > 1 ? safe_name(jb.name, false) : std::string();
    fs::path dest = pack.empty() ? fs::path(jb.dir) : fs::path(jb.dir) / pack;
    std::error_code ec;
    fs::create_directories(dest, ec);
    int saved = 0, total = (int)data.size();
    std::string last;
    for (int i = 0; i < total && g_run.load(); i++) {
        set_status(jb.seq, "downloading", std::to_string(i + 1) + "/" + std::to_string(total));
        auto &m = data[(size_t)i];
        std::string murl = m.value("model_url", std::string());
        if (murl.empty()) continue;
        std::string base = safe_name(m.value("name", std::string("model")), true);
        fs::path final_path = dest / (base + ".nam");
        /* Written under a hidden name, renamed when complete: BROWSE rescans while this runs and
         * must never list (or load) a half-written capture. */
        fs::path part = dest / ("." + base + ".part");
        FILE *f = fopen(part.c_str(), "wb");
        if (!f) continue;
        long c2 = http(murl, nullptr, tok, nullptr, f, 120);
        fclose(f);
        if (c2 == 200) { fs::rename(part, final_path, ec); if (!ec) { saved++; last = base; } }
        else fs::remove(part, ec);
    }
    if (!g_run.load()) return;
    if (saved == 0) { if (!pack.empty()) fs::remove(dest, ec); set_status(jb.seq, "error", "download failed"); return; }
    std::lock_guard<std::mutex> lk(g_mtx);
    g_status.seq = jb.seq; g_status.state = "idle"; g_status.message = std::to_string(saved);
    g_status.last_download = pack.empty() ? last : pack;
}

/* One step of the device sign-in, if it is due: fetch a code, or ask whether it was approved. */
void device_step() {
    std::string cid, dcode;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (!g_dev_active || g_status.signed_in) { g_dev_active = false; return; }
        long long now = (long long)time(nullptr);
        if (now < g_dev_next) return;
        if (!g_dev_code.empty() && now >= g_dev_expires) {   /* code ran out unused */
            g_dev_code.clear(); g_status.user_code.clear(); g_status.verify_url.clear();
            if (++g_dev_renewals > DEV_RENEWALS) {
                g_dev_active = false;
                g_status.signin_note = "code expired";
                return;
            }
        }
        cid = g_client_id; dcode = g_dev_code;
    }
    if (dcode.empty()) {
        std::string body = "client_id=" + urlenc(cid), resp;
        long code = http(std::string(API) + "/oauth/device_authorization", &body, "", &resp);
        std::lock_guard<std::mutex> lk(g_mtx);
        long long now = (long long)time(nullptr);
        try {
            auto j = json::parse(resp);
            if (code != 200 || j.value("device_code", std::string()).empty()) throw 0;
            g_dev_code = j.value("device_code", std::string());
            g_status.user_code = j.value("user_code", std::string());
            g_status.verify_url = j.value("verification_uri_complete", j.value("verification_uri", std::string()));
            g_dev_expires = now + j.value("expires_in", 600LL);
            g_dev_interval = std::max(1, j.value("interval", 5));
            g_dev_next = now + g_dev_interval;
            g_status.signin_note.clear();
        } catch (...) {
            g_status.signin_note = code == 200 ? "bad reply from Tone3000" : http_error(code);
            g_dev_next = now + 15;   /* offline or refused: try again shortly */
        }
        return;
    }
    std::string err;
    long code = token_request("grant_type=" + urlenc("urn:ietf:params:oauth:grant-type:device_code") + "&device_code=" + urlenc(dcode) +
                              "&client_id=" + urlenc(cid), &err);
    if (code == 200) return;   /* token_request ended the flow */
    std::lock_guard<std::mutex> lk(g_mtx);
    long long now = (long long)time(nullptr);
    if (dcode != g_dev_code) return;
    if (err == "slow_down") g_dev_interval += 5;
    if (err == "expired_token" || err == "access_denied") g_dev_expires = now;   /* next step treats it as run out */
    else if (code > 0 && err != "authorization_pending" && err != "slow_down") {   /* invalid_client, invalid_grant, ... */
        g_dev_active = false; g_dev_code.clear(); g_status.user_code.clear(); g_status.verify_url.clear();
        g_status.signin_note = err.empty() ? http_error(code) : err;
        return;
    }
    g_dev_next = now + g_dev_interval;
}

void worker_main() {
    while (true) {
        Job jb;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(g_mtx);
            auto ready = [] { return !g_run.load() || !g_jobs.empty(); };
            if (g_dev_active) {
                long long wait_s = std::max(0LL, g_dev_next - (long long)time(nullptr));
                g_cv.wait_for(lk, std::chrono::seconds(wait_s), ready);
            } else g_cv.wait(lk, [&] { return ready() || g_dev_active; });
            if (!g_run.load()) return;
            if (!g_jobs.empty()) { jb = g_jobs.front(); g_jobs.pop_front(); have = true; }
        }
        if (!load_curl()) { if (have) set_status(jb.seq, "error", "libcurl not found"); else { std::lock_guard<std::mutex> lk(g_mtx); g_dev_active = false; } continue; }
        if (have) { if (jb.download) do_download(jb); else do_search(jb); }
        device_step();
    }
}

/* ---------------- sign-in web page (LAN :8090) ---------------- */

/* TLS for the page: libssl (OpenSSL 3, or 1.1) loaded at runtime, like libcurl. The certificate is
 * self-signed and made once, the first time a browser asks for https; if libssl or openssl is
 * missing, https connections are just closed and plain http keeps working. */
struct Ssl {
    void *h = nullptr, *ctx = nullptr;
    bool tried = false;
    const void *(*server_method)() = nullptr;
    void *(*ctx_new)(const void *) = nullptr;
    int (*use_chain)(void *, const char *) = nullptr;
    int (*use_key)(void *, const char *, int) = nullptr;
    void *(*ssl_new)(void *) = nullptr;
    int (*set_fd)(void *, int) = nullptr;
    int (*accept)(void *) = nullptr;
    int (*read)(void *, void *, int) = nullptr;
    int (*write)(void *, const void *, int) = nullptr;
    int (*shutdown)(void *) = nullptr;
    void (*free_)(void *) = nullptr;
} S;
/* Run openssl to make the key and certificate. Called from the server thread only. */
bool make_cert(const std::string &dir, const std::string &cert, const std::string &key) {
    const char *bin = nullptr;
    for (const char *b : {"/usr/bin/openssl", "/bin/openssl", "/usr/local/bin/openssl"})
        if (access(b, X_OK) == 0) { bin = b; break; }
    if (!bin) return false;
    mkdir(dir.c_str(), 0700);
    std::string ct = cert + ".tmp", kt = key + ".tmp", san = "subjectAltName=IP:" + lan_ip() + ",IP:127.0.0.1,DNS:localhost";
    const char *argv[] = {bin, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                          "-days", "3650", "-subj", "/CN=NAM Tone3000 sign-in", "-addext", san.c_str(),
                          "-keyout", kt.c_str(), "-out", ct.c_str(), nullptr};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, bin, &fa, nullptr, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    int st = 0;
    if (rc != 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        unlink(ct.c_str()); unlink(kt.c_str());
        return false;
    }
    chmod(kt.c_str(), 0600);
    return rename(kt.c_str(), key.c_str()) == 0 && rename(ct.c_str(), cert.c_str()) == 0;
}
bool ssl_ready() {
    if (S.tried) return S.ctx != nullptr;
    S.tried = true;
    for (const char *name : {"libssl.so.3", "libssl.so.1.1", "libssl.so"})
        if ((S.h = dlopen(name, RTLD_NOW | RTLD_LOCAL))) break;
    if (!S.h) return false;
    S.server_method = (const void *(*)())dlsym(S.h, "TLS_server_method");
    S.ctx_new = (void *(*)(const void *))dlsym(S.h, "SSL_CTX_new");
    S.use_chain = (int (*)(void *, const char *))dlsym(S.h, "SSL_CTX_use_certificate_chain_file");
    S.use_key = (int (*)(void *, const char *, int))dlsym(S.h, "SSL_CTX_use_PrivateKey_file");
    S.ssl_new = (void *(*)(void *))dlsym(S.h, "SSL_new");
    S.set_fd = (int (*)(void *, int))dlsym(S.h, "SSL_set_fd");
    S.accept = (int (*)(void *))dlsym(S.h, "SSL_accept");
    S.read = (int (*)(void *, void *, int))dlsym(S.h, "SSL_read");
    S.write = (int (*)(void *, const void *, int))dlsym(S.h, "SSL_write");
    S.shutdown = (int (*)(void *))dlsym(S.h, "SSL_shutdown");
    S.free_ = (void (*)(void *))dlsym(S.h, "SSL_free");
    if (!(S.server_method && S.ctx_new && S.use_chain && S.use_key && S.ssl_new && S.set_fd && S.accept && S.read && S.write &&
          S.shutdown && S.free_))
        return false;
    std::string dir = std::string(CONF_DIR) + "/https", cert = dir + "/cert.pem", key = dir + "/key.pem";
    if ((access(cert.c_str(), R_OK) != 0 || access(key.c_str(), R_OK) != 0) && !make_cert(dir, cert, key)) return false;
    void *ctx = S.ctx_new(S.server_method());
    if (!ctx) return false;
    if (S.use_chain(ctx, cert.c_str()) != 1 || S.use_key(ctx, key.c_str(), 1 /* SSL_FILETYPE_PEM */) != 1) return false;   /* ctx leaks once; harmless */
    S.ctx = ctx;
    return true;
}

/* With MPC Gateway installed, put this page behind it at /nam/. Caddy reads routes.d when it
 * (re)starts, so a first install shows up there after MPC's next start. */
void write_gateway_route() {
    struct stat st;
    if (stat(GATEWAY_DIR, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    std::string dir = std::string(GATEWAY_DIR) + "/routes.d", path = dir + "/nam-tone3000.caddy";
    std::string body = "# Written by the NAM plugin (jacob-sabella/mpc-vst-nam): its Tone3000 sign-in page at /nam/.\n"
                       "redir /nam /nam/\n"
                       "handle_path /nam/* {\n\treverse_proxy 127.0.0.1:" + std::to_string(LOGIN_PORT) + "\n}\n";
    if (read_file(path) == body) return;
    mkdir(dir.c_str(), 0755);
    write_file_atomic(path, body);
}

struct Conn { int fd; void *ssl = nullptr; };
void send_all(Conn &c, const std::string &s) {
    size_t off = 0;
    while (off < s.size()) {
        long w = c.ssl ? S.write(c.ssl, s.data() + off, (int)std::min<size_t>(s.size() - off, 1 << 20))
                       : (long)send(c.fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (w <= 0) return;
        off += (size_t)w;
    }
}
void reply(Conn &c, const std::string &status, const std::string &body, const std::string &extra = "") {
    send_all(c, "HTTP/1.1 " + status + "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " + std::to_string(body.size()) +
                 "\r\nCache-Control: no-store\r\nConnection: close\r\n" + extra + "\r\n" + body);
}
/* Same synthwave palette as the plugin skin (layout.conf theme_*). */
std::string page(const std::string &inner) {
    return "<!doctype html><html lang=en><head><meta charset=utf-8>"
           "<meta name=viewport content=\"width=device-width,initial-scale=1\"><title>NAM x Tone3000</title><style>"
           ":root{--bg:#15101f;--panel:#1e1533;--line:#46306a;--ink:#f4ecff;--dim:#9a86c8;--pink:#ff2e88;--cyan:#24e0ff}"
           "*{box-sizing:border-box}html,body{margin:0;min-height:100%;background:var(--bg);color:var(--ink);"
           "font:16px/1.5 system-ui,-apple-system,Segoe UI,sans-serif}"
           "main{max-width:420px;margin:0 auto;padding:48px 20px}"
           ".eyebrow{font-size:12px;letter-spacing:.18em;text-transform:uppercase;color:var(--cyan);margin:0 0 8px}"
           "h1{font-size:28px;line-height:1.15;margin:0 0 16px}p{color:var(--dim);margin:0 0 16px}"
           ".card{background:var(--panel);border:1px solid var(--line);border-radius:14px;padding:20px;margin:24px 0}"
           ".row{display:flex;justify-content:space-between;gap:12px;padding:6px 0}.row span:first-child{color:var(--dim)}"
           ".ok{color:var(--cyan)}.btn{display:block;text-align:center;background:var(--pink);color:#15101f;font-weight:700;"
           "text-decoration:none;padding:14px;border-radius:10px;font-size:17px;margin-top:8px}"
           ".btn:active{transform:translateY(1px)}a.quiet{color:var(--dim);font-size:14px}"
           "</style></head><body><main>" + inner + "</main></body></html>";
}
void serve_home(Conn &fd) {
    Status st;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        want_signin_locked();   /* opening this page asks for a code too */
        st = g_status;
    }
    std::string h = "<p class=eyebrow>Neural Amp Modeler</p><h1>Tone3000 on your MPC</h1>";
    if (st.signed_in) {
        h += "<div class=card><div class=row><span>Account</span><span class=ok>Signed in</span></div>";
        if (!st.last_download.empty()) h += "<div class=row><span>Last download</span><span>" + html_esc(st.last_download) + "</span></div>";
        h += "</div><p>Browse and download from the plugin's TONE3000 tab. Captures land in BROWSE right away.</p>"
             "<a class=quiet href=signout>Sign out</a>";
        reply(fd, "200 OK", page(h));
        return;
    }
    if (!st.user_code.empty())
        h += "<p>Go to <b>tone3000.com/activate</b> on any phone or computer and enter this code. The MPC signs in "
             "by itself once you approve it.</p><div class=card><div class=row><span>Code</span><span class=ok>" +
             html_esc(st.user_code) + "</span></div></div><a class=btn href=\"" + html_esc(st.verify_url) +
             "\">Sign in with Tone3000</a>";
    else
        h += "<p>" + html_esc(st.signin_note.empty() ? "Getting a sign-in code..." : "Couldn't get a sign-in code: " + st.signin_note) + "</p>";
    /* Refresh until signed in: the code shows up, then the page flips to "Signed in". */
    reply(fd, "200 OK", page(h), "Refresh: 5\r\n");
}
void serve_signout(Conn &fd) {
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_access.clear(); g_refresh.clear(); g_expires_at = 0; g_status.signed_in = false;
        save_tokens_locked();
    }
    reply(fd, "302 Found", "", "Location: ./\r\n");   /* relative: the gateway serves this page under /nam/ */
}
void handle(int fd) {
    timeval tv{3, 0};   /* a slow or silent client can hold the server (and stop()) for 3 s at most */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    Conn c{fd};
    char buf[2048];
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, 3000) <= 0 || recv(fd, buf, 1, MSG_PEEK) != 1) return;
    if ((unsigned char)buf[0] == 0x16) {   /* TLS ClientHello: https:// */
        if (!ssl_ready()) return;
        c.ssl = S.ssl_new(S.ctx);
        if (!c.ssl) return;
        S.set_fd(c.ssl, fd);
        if (S.accept(c.ssl) != 1) { S.free_(c.ssl); return; }   /* e.g. the browser refused the certificate */
    }
    std::string req;
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192) {
        long r = c.ssl ? S.read(c.ssl, buf, sizeof buf) : (long)recv(fd, buf, sizeof buf, 0);
        if (r <= 0) break;
        req.append(buf, (size_t)r);
    }
    size_t sp1 = req.find(' '), sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
    if (sp2 != std::string::npos) {
        std::string path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        path = path.substr(0, path.find('?'));
        if (path == "/signout") serve_signout(c);
        else serve_home(c);
    }
    if (c.ssl) { S.shutdown(c.ssl); S.free_(c.ssl); }
}
void server_main() {
    write_gateway_route();
    int ls = -1;
    while (g_run.load()) {
        if (ls < 0) {   /* (re)bind; another process holding the port just means retry later */
            ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            int one = 1;
            setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            sockaddr_in a{};
            a.sin_family = AF_INET; a.sin_port = htons(LOGIN_PORT); a.sin_addr.s_addr = INADDR_ANY;
            if (bind(ls, (sockaddr *)&a, sizeof a) != 0 || listen(ls, 8) != 0) {
                close(ls); ls = -1;
                for (int i = 0; i < 50 && g_run.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
        }
        pollfd p{ls, POLLIN, 0};
        if (poll(&p, 1, 250) <= 0) continue;
        int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        handle(fd);
        close(fd);
    }
    if (ls >= 0) close(ls);
}

}  // namespace

void start() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_refs++ > 0) return;
    load_config_locked();
    g_run = true;
    g_worker = std::thread(worker_main);
    g_server = std::thread(server_main);
}
void stop() {
    std::thread w, s;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_refs == 0 || --g_refs > 0) return;
        g_run = false;
        g_jobs.clear();
        w = std::move(g_worker); s = std::move(g_server);
    }
    g_cv.notify_all();
    if (w.joinable()) w.join();
    if (s.joinable()) s.join();
}

static long long next_seq_locked() {
    long long s = (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    g_last_seq = s > g_last_seq ? s : g_last_seq + 1;
    return g_last_seq;
}
long long browse(const void *owner, int sort, int page, int page_size, const Filters &filt) {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (auto it = g_jobs.begin(); it != g_jobs.end();)
        it = (!it->download && it->owner == owner) ? g_jobs.erase(it) : it + 1;
    Job jb{next_seq_locked(), owner, false, sort, page, page_size, 0, "", "", filt};
    g_jobs.push_back(jb);
    g_cv.notify_all();
    return jb.seq;
}
long long download(const void *owner, long long tone_id, const std::string &tone_name, const std::string &models_dir,
                   const Filters &filt) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Job jb{next_seq_locked(), owner, true, 0, 0, 0, tone_id, tone_name, models_dir, filt};
    g_jobs.push_back(jb);
    g_cv.notify_all();
    return jb.seq;
}
Status status() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_status;
}
bool results(long long seq, Results &out) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_results.find(seq);
    if (it == g_results.end()) return false;
    out = it->second;
    return true;
}

}  // namespace t3k
