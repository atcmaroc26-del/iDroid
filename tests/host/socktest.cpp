// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the guest's MSG_OOB through kernel/bsd_net.cpp (built for Android, run on
// the device, or on arm64 Linux): Darwin's MSG_OOB is 0x1, as Linux's is, but the guest's
// send/receive flags are translated one by one and it was not among them, so a recv that
// asked for the urgent byte got ordinary stream data instead. Over a loopback TCP
// connection an urgent byte and a normal one are sent, and the guest's recv(MSG_OOB) must
// return the urgent one, as XNU's does.
//   scripts/test-host.sh
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../../kernel/darwin.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/log.h"
#include "../../kernel/path.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "/data/local/tmp/idroid/socktest";
uint32_t g_log_mask = 0;
static bool g_capture_log;
static bool g_capture_text;
static unsigned g_logged_lines;
static char g_log_text[131072];
static size_t g_log_used;
static char g_last_log[4608];
void logf(const char* fmt, ...) {
  char line[4608];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (!g_capture_log) {
    fputs(line, stderr);
    fputc(10, stderr);
    return;
  }
  ++g_logged_lines;
  snprintf(g_last_log, sizeof g_last_log, "%s", line);
  if (g_capture_text && g_log_used < sizeof g_log_text - 1) {
    size_t room = sizeof g_log_text - 1 - g_log_used;
    size_t len = static_cast<size_t>(n) < room ? static_cast<size_t>(n) : room;
    memcpy(g_log_text + g_log_used, line, len);
    g_log_used += len;
    if (g_log_used < sizeof g_log_text - 1) g_log_text[g_log_used++] = '\n';
    g_log_text[g_log_used] = 0;
  }
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
namespace path {
const char* root() { return "/"; }
const char* shm_dir() { return "/unused"; }
size_t root_len() { return 1; }
int resolve(const char* guest, bool, char* host_out, char*, const char*) {
  snprintf(host_out, kMax, "%s", guest);
  return 0;
}
}  // namespace path
namespace memobj {
bool prepare_write(uint64_t, uint64_t) { return false; }
}  // namespace memobj
namespace kevent {
void socket_connecting(int) {}
void fd_replaced(int) {}
}  // namespace kevent
// bsd_net.cpp asks torch whether a socket fd is a writable /dev/idroid-torch descriptor, to
// refuse SCM_RIGHTS of its opener-scoped write access (kernel/torch.cpp). This test is not of
// torch, and no /dev/idroid-torch is opened here, so neither answer ever matches.
namespace torch {
bool is_inherited_writable(int) { return false; }
bool is_writable_fd(int) { return false; }
}  // namespace torch
}  // namespace idroid

namespace idroid::trap {
bool net_call(int n, const uint64_t* a, Sys* out);
Sys resolve4(const uint64_t* a);
}

using namespace idroid;
using namespace idroid::gen;

// The guest's memory is the host's here, at an address in the guest range.
static uint8_t* gmem;
static uint64_t G(size_t off) { return reinterpret_cast<uint64_t>(gmem + off); }
template <typename T>
static T* P(size_t off) { return reinterpret_cast<T*>(gmem + off); }

constexpr size_t kLen = 256, kAddr = 512, kPeer = 1024, kData = 1536;
static int failures;

static void check(const char* what, bool ok) {
  printf("%s: %s\n", what, ok ? "ok" : "FAILED");
  if (!ok) ++failures;
}

static bool trace_has(const char* text) { return strstr(g_log_text, text) != nullptr; }

static bool guest_map() {
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
  const uint64_t hints[] = {vm::kGuestLo, vm::kGuestLo + (1ull << 32), vm::kGuestLo + (1ull << 33)};
  for (uint64_t hint : hints) {
    void* p = mmap(reinterpret_cast<void*>(hint), 1 << 20, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != MAP_FAILED) {
      gmem = static_cast<uint8_t*>(p);
      return true;
    }
  }
  perror("mmap guest memory");
  return false;
}

static trap::Sys call(int n, std::initializer_list<uint64_t> args) {
  uint64_t a[8] = {};
  size_t i = 0;
  for (uint64_t v : args) a[i++] = v;
  trap::Sys r;
  if (!trap::net_call(n, a, &r)) return trap::Sys::fail(-1);
  return r;
}

// Darwin's sockaddr_in: a length byte, a family byte, then the port and address, the
// same as the host's after those two.
static void darwin_in(size_t off, uint16_t port, uint32_t addr) {
  uint8_t* p = gmem + off;
  memset(p, 0, 16);
  p[0] = 16;
  p[1] = 2;
  memcpy(p + 2, &port, 2);
  memcpy(p + 4, &addr, 4);
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (!guest_map()) return 1;
  g_capture_log = true;
  g_capture_text = true;
  g_log_mask = static_cast<uint32_t>(Log::kNet);

  // Darwin IP_BOUND_IF can select the guest's only external interface without
  // confusing that index with an Android interface. Other scopes must not become
  // an unbound host socket.
  int scoped = static_cast<int>(call(B_socket, {2, SOCK_DGRAM, 0}).v0);
  *P<int32_t>(kData) = 4;
  trap::Sys r = call(B_setsockopt, {static_cast<uint64_t>(scoped), IPPROTO_IP, 25, G(kData), 4});
  check("IP_BOUND_IF accepts en0", r.err == 0);
  *P<int32_t>(kData) = 0;
  r = call(B_setsockopt, {static_cast<uint64_t>(scoped), IPPROTO_IP, 25, G(kData), 4});
  check("IP_BOUND_IF clears the scope", r.err == 0);
  *P<int32_t>(kData) = 999;
  r = call(B_setsockopt, {static_cast<uint64_t>(scoped), IPPROTO_IP, 25, G(kData), 4});
  check("IP_BOUND_IF rejects an unknown interface", r.err == darwin::ENXIO_);
  *P<int32_t>(kData) = 4;
  r = call(B_setsockopt, {static_cast<uint64_t>(scoped), IPPROTO_IP, 25, G(kData), 3});
  check("IP_BOUND_IF checks the value size", r.err == darwin::EINVAL_);
  *P<int32_t>(kData) = -1;
  *P<uint32_t>(kLen) = 4;
  r = call(B_getsockopt, {static_cast<uint64_t>(scoped), IPPROTO_IP, 25, G(kData), G(kLen)});
  check("IP_BOUND_IF get reports no host binding",
        r.err == 0 && *P<uint32_t>(kLen) == 4 && *P<int32_t>(kData) == 0);
  close(scoped);

  // A listener on the loopback and one connection to it.
  r = call(B_socket, {2, SOCK_STREAM, 0});
  int listener = static_cast<int>(r.v0);
  check("socket(AF_INET, SOCK_STREAM)", r.err == 0 && listener >= 0);
  darwin_in(kAddr, 0, htonl(INADDR_LOOPBACK));
  r = call(B_bind, {static_cast<uint64_t>(listener), G(kAddr), 16});
  check("bind(127.0.0.1:0)", r.err == 0);
  *P<uint32_t>(kLen) = 16;
  r = call(B_getsockname, {static_cast<uint64_t>(listener), G(kAddr), G(kLen)});
  uint16_t port = 0;
  memcpy(&port, gmem + kAddr + 2, sizeof port);
  check("getsockname", r.err == 0 && port != 0);
  r = call(B_listen, {static_cast<uint64_t>(listener), 8});
  check("listen", r.err == 0);

  int client = static_cast<int>(call(B_socket, {2, SOCK_STREAM, 0}).v0);
  darwin_in(kAddr, port, htonl(INADDR_LOOPBACK));
  r = call(B_connect, {static_cast<uint64_t>(client), G(kAddr), 16});
  check("connect to the listener", r.err == 0);
  *P<uint32_t>(kLen) = 16;
  r = call(B_accept, {static_cast<uint64_t>(listener), G(kPeer), G(kLen)});
  int server = static_cast<int>(r.v0);
  check("accept", r.err == 0 && server >= 0);

  // The urgent byte arrives first, then a normal one. A recv that asks for the urgent
  // byte must get it, not the normal byte that follows it in the stream.
  const char urgent = 'A', normal = 'B';
  check("send an urgent byte", send(client, &urgent, 1, MSG_OOB) == 1);
  check("send a normal byte", send(client, &normal, 1, 0) == 1);
  memset(gmem + kData, 0, 16);
  r = call(B_recvfrom, {static_cast<uint64_t>(server), G(kData), 4, 0x1 /* Darwin MSG_OOB */, 0, 0});
  check("recv(MSG_OOB) returns the urgent byte",
        r.err == 0 && r.v0 == 1 && *P<char>(kData) == urgent);

  check("net trace records IP_BOUND_IF set",
        trace_has("setsockopt(fd ") && trace_has("level 0, opt 0x19, len 4) = 0, value 4 (0x4)"));
  check("net trace records IP_BOUND_IF errors", trace_has("level 0, opt 0x19, len 4) = errno 6"));
  check("net trace records IP_BOUND_IF get",
        trace_has("getsockopt(fd ") && trace_has("value 0 (0)"));
  check("net trace records IPv4 bind and getsockname",
        trace_has("127.0.0.1:0) = 0") && trace_has("getsockname(fd "));
  char connected[96];
  snprintf(connected, sizeof connected, "connect(fd %d, 127.0.0.1:%u) = 0", client, ntohs(port));
  check("net trace records IPv4 destination", trace_has(connected));
  check("net trace omits successful stream receives", !trace_has("recvfrom("));

  unsigned before_unix = g_logged_lines;
  int local = static_cast<int>(call(B_socket, {1, SOCK_STREAM, 0}).v0);
  int pair[2] = {-1, -1};
  memcpy(gmem + kPeer, pair, sizeof pair);
  r = call(B_socketpair, {1, SOCK_STREAM, 0, G(kPeer)});
  memcpy(pair, gmem + kPeer, sizeof pair);
  check("Unix socket fixture", local >= 0 && r.err == 0 && pair[0] >= 0 && pair[1] >= 0);
  check("net trace omits local Unix IPC", g_logged_lines == before_unix);
  close(local);
  close(pair[0]);
  close(pair[1]);

  memcpy(gmem + kPeer, "127.0.0.1", 10);
  *P<size_t>(kLen) = 16;
  uint64_t resolve_args[8] = {};
  resolve_args[2] = G(kData);
  resolve_args[3] = G(kLen);
  resolve_args[4] = G(kPeer);
  resolve_args[5] = 9;
  r = trap::resolve4(resolve_args);
  check("resolve4 literal address",
        r.err == 0 && *P<size_t>(kLen) == 4 && *P<uint8_t>(kData) == 127 &&
        trace_has("resolve4(127.0.0.1) = 127.0.0.1"));

  // Network.framework needs more than a satisfied IPv4 path: XNU marks a default route
  // RTF_GLOBAL and reports NECP_CLIENT_RESULT_FLAG_IS_GLOBAL_INTERNET with it. Without
  // that bit, Store services see a local-only path although host sockets can connect.
  r = call(B_necp_open, {0, 0, 0, 0});
  int necp = static_cast<int>(r.v0);
  check("NECP control descriptor", r.err == 0 && necp >= 0);
  memset(gmem + kPeer, 0, 16);
  memset(gmem + kData, 0, 512);
  r = call(B_necp_client_action,
           {static_cast<uint64_t>(necp), 1, G(kPeer), 16, G(kData), 512});
  check("NECP registers a client", r.err == 0 && !(*P<uint8_t>(kPeer + 9) & 1));
  r = call(B_necp_client_action,
           {static_cast<uint64_t>(necp), 4, G(kPeer), 16, G(kData), 512});
  uint32_t path_flags = 0, policy = 0, path_index = 0, mtu = 0;
  if (r.v0 == 36) {
    memcpy(&path_flags, gmem + kData + 5, 4);
    memcpy(&policy, gmem + kData + 14, 4);
    memcpy(&path_index, gmem + kData + 23, 4);
    memcpy(&mtu, gmem + kData + 32, 4);
  }
  constexpr uint32_t kHasIpv4 = 0x4, kSatisfied = 0x20, kGlobalInternet = 0x100000;
  const uint32_t online_flags = kHasIpv4 | kSatisfied | kGlobalInternet;
  bool path_layout = r.err == 0 && r.v0 == 36 && *P<uint8_t>(kData) == 7 &&
                     *P<uint8_t>(kData + 9) == 2 && *P<uint8_t>(kData + 18) == 5 &&
                     *P<uint8_t>(kData + 27) == 10 && policy == 1 && path_index == 4 && mtu == 1500;
  check("NECP online path is IPv4, satisfied and global",
        path_layout && path_flags == ((path_flags & kHasIpv4) ? online_flags : 0));
  if (path_flags & kHasIpv4)
    check("net trace records global NECP path", trace_has("route flags 0x100024"));
  close(necp);

  darwin_in(kAddr, 443, htonl(0x08080808));
  r = call(B_sendto, {~0ull, G(kData), 1, 0, G(kAddr), 16});
  check("net trace records send failures",
        r.err == darwin::EBADF_ && trace_has("sendto(fd ") && trace_has("= errno 9"));

  // A stuck or chatty daemon must not turn opt-in diagnosis into an unbounded log.
  g_capture_text = false;
  g_logged_lines = 0;
  g_last_log[0] = 0;
  for (int i = 0; i < 4200; ++i) call(B_listen, {static_cast<uint64_t>(listener), 8});
  check("net trace caps its output",
        g_logged_lines > 0 && g_logged_lines < 4200 &&
        strstr(g_last_log, "net trace limit (4096 lines)") != nullptr);
  g_log_mask = 0;
  g_capture_log = false;

  close(server);
  close(client);
  close(listener);
  if (failures) {
    fprintf(stderr, "socktest: %d failed\n", failures);
    return 1;
  }
  printf("socktest: all ok\n");
  return 0;
}
