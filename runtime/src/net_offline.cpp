// Networking (cellNetCtl, the game update check in libnetctl, sys_net sockets): out of scope for the
// rfom ports, so the console has no network. cellNetCtl initialises and reports the Disconnected
// state (GetInfo and the "connect" dialog fail with "not connected"); every socket call fails with
// -1 and name lookups return NULL. The pure address helpers (inet_*) do their usual local work.
// HTTP / HTTPS / SSL initialise but never connect.
// R3 initialises sys_net and opens sockets after the brightness screen; with the default stub
// (CELL_OK, outputs untouched) it would believe calls had succeeded.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace rfom::hle {

namespace {

using namespace lv2;

// --- cellNetCtl --------------------------------------------------------------------------------
constexpr u32 CELL_NET_CTL_ERROR_NOT_INITIALIZED = 0x80130101, CELL_NET_CTL_ERROR_NOT_TERMINATED = 0x80130102,
              CELL_NET_CTL_ERROR_INVALID_ADDR = 0x80130108, CELL_NET_CTL_ERROR_NOT_CONNECTED = 0x80130182;  // NET_NOT_CONNECTED
constexpr u32 CELL_NET_CTL_STATE_Disconnected = 0;
bool g_netctl_init = false;

void cellNetCtlInit(PPUContext& ctx, u8*) {
    if (g_netctl_init) { ctx.r[3] = CELL_NET_CTL_ERROR_NOT_TERMINATED; return; }
    g_netctl_init = true;
    log(Log::Info, "cellNetCtlInit: offline (no network)");
    ctx.r[3] = CELL_OK;
}
void cellNetCtlTerm(PPUContext& ctx, u8*) {
    ctx.r[3] = g_netctl_init ? CELL_OK : CELL_NET_CTL_ERROR_NOT_INITIALIZED;
    g_netctl_init = false;
}
// cellNetCtlGetState(s32* state)
void cellNetCtlGetState(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!g_netctl_init) { ctx.r[3] = CELL_NET_CTL_ERROR_NOT_INITIALIZED; return; }
    if (!p) { ctx.r[3] = CELL_NET_CTL_ERROR_INVALID_ADDR; return; }
    st32(base, p, CELL_NET_CTL_STATE_Disconnected);
    ctx.r[3] = CELL_OK;
}
// cellNetCtlAddHandler(handler, arg, s32* hid): kept, never called (the state never changes).
void cellNetCtlAddHandler(PPUContext& ctx, u8* base) {
    static u32 next_hid = 1;
    u32 p = u32(ctx.r[5]);
    if (!g_netctl_init) { ctx.r[3] = CELL_NET_CTL_ERROR_NOT_INITIALIZED; return; }
    if (!ctx.r[3] || !p) { ctx.r[3] = CELL_NET_CTL_ERROR_INVALID_ADDR; return; }
    st32(base, p, next_hid++);
    ctx.r[3] = CELL_OK;
}
void cellNetCtlDelHandler(PPUContext& ctx, u8*) { ctx.r[3] = g_netctl_init ? CELL_OK : CELL_NET_CTL_ERROR_NOT_INITIALIZED; }
// cellNetCtlGetInfo(code, info*) and cellNetCtlNetStartDialogLoadAsync(param*): no connection.
void netctl_not_connected(PPUContext& ctx, u8*) {
    ctx.r[3] = g_netctl_init ? CELL_NET_CTL_ERROR_NOT_CONNECTED : CELL_NET_CTL_ERROR_NOT_INITIALIZED;
}
void netctl_ok(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

// --- sys_net -----------------------------------------------------------------------------------
void net_fail(PPUContext& ctx, u8*) { ctx.r[3] = u64(s64(-1)); }   // sockets: -1
void net_null(PPUContext& ctx, u8*) { ctx.r[3] = 0; }              // gethostby*: NULL

// in_addr_t inet_addr(const char*): the dotted address in network order, INADDR_NONE if invalid.
bool parse_ipv4(const std::string& s, u32& out) {
    unsigned a, b, c, d;
    char tail;
    if (std::sscanf(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return false;
    out = (a << 24) | (b << 16) | (c << 8) | d;
    return true;
}
std::string guest_cstr(u8* base, u32 p) { return p ? std::string(reinterpret_cast<const char*>(base + p), strnlen(reinterpret_cast<const char*>(base + p), 64)) : std::string(); }
void inet_addr_(PPUContext& ctx, u8* base) {
    u32 a;
    ctx.r[3] = parse_ipv4(guest_cstr(base, u32(ctx.r[3])), a) ? a : 0xFFFFFFFFu;
}
// int inet_aton(const char*, struct in_addr*)
void inet_aton_(PPUContext& ctx, u8* base) {
    u32 a, p = u32(ctx.r[4]);
    if (!parse_ipv4(guest_cstr(base, u32(ctx.r[3])), a)) { ctx.r[3] = 0; return; }
    if (p) st32(base, p, a);
    ctx.r[3] = 1;
}
// char* inet_ntoa(struct in_addr): passed by value (r3), result in a static buffer
void inet_ntoa_(PPUContext& ctx, u8* base) {
    static u32 buf = mem::alloc(16, 16);
    u32 a = u32(ctx.r[3]);
    std::snprintf(reinterpret_cast<char*>(base + buf), 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    ctx.r[3] = buf;
}
// const char* inet_ntop(int af, const void* src, char* dst, socklen_t size): IPv4 only
void inet_ntop_(PPUContext& ctx, u8* base) {
    u32 af = u32(ctx.r[3]), src = u32(ctx.r[4]), dst = u32(ctx.r[5]), size = u32(ctx.r[6]);
    if (af != 2 || !src || !dst || size < 16) { ctx.r[3] = 0; return; }
    u32 a = ld32(base, src);
    std::snprintf(reinterpret_cast<char*>(base + dst), size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    ctx.r[3] = dst;
}

// --- cellHttp / cellHttpUtil / cellSsl ---------------------------------------------------------
// The libraries initialise and clients / transactions get local ids, so the game's setup code
// runs; nothing ever connects (send / receive and the response getters fail), no certificates
// are loaded. (cellHttpClientPollConnections is R2's, in cell_misc.cpp.)
constexpr u32 CELL_HTTP_ERROR_NO_CONNECTION = 0x80710012, CELL_HTTP_ERROR_INVALID_ARG = 0x80710015;
constexpr u32 CELL_HTTP_UTIL_ERROR_INVALID_URI = 0x80711005;  // the URI helpers are not implemented
constexpr u32 CELL_SSL_ERROR_INVALID_CERTIFICATE = 0x80740009;  // no certificates (only reached on a connection)
std::atomic<u32> g_http_next_id{1};

// cellHttpCreateClient(CellHttpClientId* id) / cellHttpCreateTransaction(CellHttpTransId* id, client, method, uri)
void http_create(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]);
    if (!out) { ctx.r[3] = CELL_HTTP_ERROR_INVALID_ARG; return; }
    st32(base, out, g_http_next_id++);
    ctx.r[3] = CELL_OK;
}
void http_no_connection(PPUContext& ctx, u8*) { ctx.r[3] = CELL_HTTP_ERROR_NO_CONNECTION; }
void http_util_fail(PPUContext& ctx, u8*) { ctx.r[3] = CELL_HTTP_UTIL_ERROR_INVALID_URI; }
// cellSslCertificateLoader(flag, buffer, size, u32* required): no certificates, 0 bytes.
void cellSslCertificateLoader(PPUContext& ctx, u8* base) {
    if (u32 req = u32(ctx.r[6])) st32(base, req, 0);
    ctx.r[3] = CELL_OK;
}
void ssl_no_cert(PPUContext& ctx, u8*) { ctx.r[3] = CELL_SSL_ERROR_INVALID_CERTIFICATE; }

} // namespace

void register_net_offline() {
    const char* n = "cellNetCtl";
    register_import(n, "cellNetCtlInit", cellNetCtlInit);
    register_import(n, "cellNetCtlTerm", cellNetCtlTerm);
    register_import(n, "cellNetCtlGetState", cellNetCtlGetState);
    register_import(n, "cellNetCtlAddHandler", cellNetCtlAddHandler);
    register_import(n, "cellNetCtlDelHandler", cellNetCtlDelHandler);
    register_import(n, "cellNetCtlGetInfo", netctl_not_connected);
    register_import(n, "cellNetCtlNetStartDialogLoadAsync", netctl_not_connected);
    register_import(n, "cellNetCtlNetStartDialogUnloadAsync", netctl_ok);
    // The game update check (libnetctl): initialises; with no network the game never needs a check.
    register_import(n, "cellGameUpdateInit", netctl_ok);
    register_import(n, "cellGameUpdateTerm", netctl_ok);

    const char* s = "sys_net";
    register_import(s, "sys_net_initialize_network_ex", netctl_ok);
    register_import(s, "sys_net_finalize_network", netctl_ok);
    for (const char* f : {"socket", "bind", "connect", "listen", "accept", "setsockopt", "socketclose", "socketpoll",
                          "socketselect", "sendto", "recvfrom", "sendmsg", "recvmsg", "send", "recv",
                          "sys_net_show_ifconfig"})
        register_import(s, f, net_fail);
    register_import(s, "gethostbyname", net_null);
    register_import(s, "gethostbyaddr", net_null);
    register_import(s, "inet_addr", inet_addr_);
    register_import(s, "inet_aton", inet_aton_);
    register_import(s, "inet_ntoa", inet_ntoa_);
    register_import(s, "inet_ntop", inet_ntop_);

    const char* h = "cellHttp";
    for (const char* f : {"cellHttpInit", "cellHttpEnd", "cellHttpsInit", "cellHttpsEnd", "cellHttpDestroyTransaction",
                          "cellHttpRequestSetContentLength", "cellHttpClientCloseAllConnections", "cellHttpClientSetSslCallback",
                          "cellHttpClientSetProxy", "cellHttpClientSetVersion", "cellHttpClientSetPipeline",
                          "cellHttpClientSetAutoRedirect", "cellHttpClientSetAutoAuthentication", "cellHttpClientSetCookieStatus",
                          "cellHttpClientSetKeepAlive", "cellHttpClientSetUserAgent", "cellHttpClientSetHeader",
                          "cellHttpClientSetConnTimeout", "cellHttpClientSetRecvTimeout", "cellHttpClientSetSendTimeout",
                          "cellHttpClientSetResponseBufferMax"})
        register_import(h, f, netctl_ok);
    register_import(h, "cellHttpCreateClient", http_create);
    register_import(h, "cellHttpCreateTransaction", http_create);
    for (const char* f : {"cellHttpSendRequest", "cellHttpRecvResponse", "cellHttpResponseGetStatusCode",
                          "cellHttpResponseGetContentLength"})
        register_import(h, f, http_no_connection);
    register_import("cellHttpUtil", "cellHttpUtilParseUri", http_util_fail);
    register_import("cellHttpUtil", "cellHttpUtilEscapeUri", http_util_fail);

    const char* l = "cellSsl";
    register_import(l, "cellSslInit", netctl_ok);
    register_import(l, "cellSslEnd", netctl_ok);
    register_import(l, "cellSslCertificateLoader", cellSslCertificateLoader);
    for (const char* f : {"cellSslCertGetNameEntryInfo", "cellSslCertGetRsaPublicKeyExponent", "cellSslCertGetSubjectName",
                          "cellSslCertGetNameEntryCount", "cellSslCertGetSerialNumber", "cellSslCertGetRsaPublicKeyModulus",
                          "cellSslCertGetIssuerName", "cellSslCertGetPublicKey"})
        register_import(l, f, ssl_no_cert);
}

} // namespace rfom::hle
