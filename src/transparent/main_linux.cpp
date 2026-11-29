#if defined(__linux__)

#include <uv.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "transparent/linux_redirect.h"
#include "transparent/relay.h"

#ifndef UVSCOPE_VERSION
#define UVSCOPE_VERSION "0.0.0"
#endif

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true); }

void usage() {
  std::printf(
      "uvscope-transparent %s\n"
      "\n"
      "Linux transparent capture helper (TCP). Requires root: it installs an\n"
      "nftables nat/output redirect and reads SO_ORIGINAL_DST from accepted\n"
      "sockets. The WinDivert driver is Windows-only.\n"
      "\n"
      "Usage:\n"
      "  uvscope-transparent --run --socks5 HOST:PORT --uvscope-uid N [options]\n"
      "  uvscope-transparent --remove-rules\n"
      "\n"
      "  --run              Install the redirect and tunnel connections.\n"
      "  --socks5 H:P       uvscope's SOCKS5 endpoint.\n"
      "  --socks5-user U    RFC 1929 username for that endpoint.\n"
      "  --socks5-pass P    RFC 1929 password.\n"
      "  --uvscope-uid N    uvscope's uid; its outbound is never redirected.\n"
      "                     Required when uvscope shares this netns and the\n"
      "                     redirect covers every destination.\n"
      "  --target CIDR      Only redirect this destination (smoke tests).\n"
      "  --remove-rules     Remove the nftables table and exit.\n"
      "  --version / --help\n",
      UVSCOPE_VERSION);
}

bool parse_socks5(const std::string& text, std::string* host, int* port) {
  const std::size_t colon = text.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
    return false;
  }
  *host = text.substr(0, colon);
  *port = std::atoi(text.c_str() + colon + 1);
  return *port > 0 && *port <= 65535;
}

}  // namespace

int main(int argc, char** argv) {
  std::string socks5_host;
  int socks5_port = 0;
  std::string username;
  std::string password;
  std::string target_cidr;
  int uvscope_uid = -1;
  bool run = false;
  bool remove_rules = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&](std::string* out) -> bool {
      if (i + 1 >= argc) return false;
      *out = argv[++i];
      return true;
    };
    std::string text;
    if (arg == "--run") {
      run = true;
    } else if (arg == "--socks5") {
      if (!value(&text) || !parse_socks5(text, &socks5_host, &socks5_port)) {
        std::fprintf(stderr, "--socks5 needs HOST:PORT\n");
        return 1;
      }
    } else if (arg == "--socks5-user") {
      if (!value(&username)) return 1;
    } else if (arg == "--socks5-pass") {
      if (!value(&password)) return 1;
    } else if (arg == "--uvscope-uid") {
      if (!value(&text)) return 1;
      uvscope_uid = std::atoi(text.c_str());
    } else if (arg == "--target") {
      if (!value(&target_cidr)) return 1;
    } else if (arg == "--remove-rules") {
      remove_rules = true;
    } else if (arg == "--version") {
      std::printf("uvscope-transparent %s\n", UVSCOPE_VERSION);
      return 0;
    } else if (arg == "--help" || arg == "-h") {
      usage();
      return 0;
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
      usage();
      return 1;
    }
  }

  if (remove_rules) {
    uvscope::transparent::remove_redirect();
    std::printf("transparent: nftables table removed\n");
    return 0;
  }
  if (!run) {
    usage();
    return 1;
  }
  if (socks5_host.empty() || socks5_port <= 0) {
    std::fprintf(stderr, "--run requires --socks5 HOST:PORT\n");
    return 1;
  }
  if (uvscope_uid < 0 && target_cidr.empty()) {
    std::fprintf(stderr,
                 "transparent: warning: no --uvscope-uid and no --target; if "
                 "uvscope shares this network namespace its outbound would be "
                 "redirected again\n");
  }

  std::string error;
  if (!uvscope::transparent::probe_socks5(socks5_host, socks5_port, username,
                                          password, &error)) {
    std::fprintf(stderr, "transparent: %s\n", error.c_str());
    std::fprintf(stderr,
                 "refusing to redirect traffic without a working endpoint\n");
    return 5;
  }

  auto resolve = [](uvcpp::uvcpp_tcp_client* client, std::string* host,
                    int* port) {
    if (client == nullptr || client->get_tcp() == nullptr) return false;
    uv_handle_t* handle = client->get_tcp()->get_handle();
    if (handle == nullptr) return false;
    int fd = -1;
    if (uv_fileno(handle, &fd) != 0 || fd < 0) return false;
    return uvscope::transparent::original_destination(fd, host, port);
  };
  uvscope::transparent::Relay relay(socks5_host, socks5_port, username,
                                    password, resolve);
  if (!relay.start(&error)) {
    std::fprintf(stderr, "relay: %s\n", error.c_str());
    return 4;
  }
  if (!uvscope::transparent::install_redirect(relay.port(), uvscope_uid,
                                              target_cidr, &error)) {
    std::fprintf(stderr, "transparent: %s\n", error.c_str());
    relay.stop();
    return 3;
  }

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  std::printf("transparent: relay=127.0.0.1:%u socks5=%s:%d redirect=%s\n",
              relay.port(), socks5_host.c_str(), socks5_port,
              target_cidr.empty() ? "all" : target_cidr.c_str());
  while (!g_stop.load()) {
    relay.poll_once();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  uvscope::transparent::remove_redirect();
  relay.stop();
  std::printf("transparent: stopped, nftables table removed\n");
  return 0;
}

#endif  // __linux__
