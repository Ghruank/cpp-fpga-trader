// Thin wrappers around UDP multicast sockets.
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace net {

struct Endpoints {
  std::string group_a = "239.10.0.1";
  std::string group_b = "239.10.0.2";
  std::uint16_t feed_port = 26400;     // multicast data, and retransmissions back to us
  std::uint16_t request_port = 26401;  // where to ask for retransmissions
  std::uint16_t order_port = 26402;
};

inline sockaddr_in address(const std::string& ip, std::uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1)
    throw std::invalid_argument("bad IPv4 address: " + ip);
  return a;
}

class UdpSocket {
 public:
  UdpSocket() : fd_(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) { check(fd_, "socket"); }
  ~UdpSocket() { if (fd_ >= 0) ::close(fd_); }
  UdpSocket(UdpSocket&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  UdpSocket& operator=(UdpSocket&&) = delete;

  template <class T>
  void set(int level, int option, const T& value) {
    check(::setsockopt(fd_, level, option, &value, sizeof value), "setsockopt");
  }
  void bind(const std::string& ip, std::uint16_t port) {
    set(SOL_SOCKET, SO_REUSEADDR, 1);
    const sockaddr_in a = address(ip, port);
    check(::bind(fd_, reinterpret_cast<const sockaddr*>(&a), sizeof a), "bind");
  }
  void connect(const std::string& ip, std::uint16_t port) {
    const sockaddr_in a = address(ip, port);
    check(::connect(fd_, reinterpret_cast<const sockaddr*>(&a), sizeof a), "connect");
  }
  void join(const std::string& group, const std::string& local_ip) {
    ip_mreq m{};
    m.imr_multiaddr = address(group, 0).sin_addr;
    m.imr_interface = address(local_ip, 0).sin_addr;
    set(IPPROTO_IP, IP_ADD_MEMBERSHIP, m);
  }
  void send_multicast_from(const std::string& local_ip) {
    set(IPPROTO_IP, IP_MULTICAST_IF, address(local_ip, 0).sin_addr);
    set(IPPROTO_IP, IP_MULTICAST_LOOP, static_cast<unsigned char>(1));
  }

  bool send(std::span<const std::byte> data) {
    return ::send(fd_, data.data(), data.size(), 0) == static_cast<ssize_t>(data.size());
  }
  bool send_to(std::span<const std::byte> data, const sockaddr_in& to) {
    return ::sendto(fd_, data.data(), data.size(), 0, reinterpret_cast<const sockaddr*>(&to),
                    sizeof to) == static_cast<ssize_t>(data.size());
  }
  int fd() const { return fd_; }

  static void check(int result, const char* what) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), what);
  }

 private:
  int fd_;
};

// Receives the feed through the normal kernel network stack. It spins on
// non-blocking reads: sleeping would save power but adds a slow wake-up.
class SocketReceiver {
 public:
  SocketReceiver(const std::string& local_ip, const Endpoints& ep) {
    socket_.set(SOL_SOCKET, SO_RCVBUF, 4 << 20);
    socket_.bind("0.0.0.0", ep.feed_port);
    socket_.join(ep.group_a, local_ip);
    socket_.join(ep.group_b, local_ip);
    for (std::size_t i = 0; i < kBatch; ++i) {
      iov_[i] = {buffers_[i].data(), buffers_[i].size()};
      messages_[i].msg_hdr = {};
      messages_[i].msg_hdr.msg_iov = &iov_[i];
      messages_[i].msg_hdr.msg_iovlen = 1;
    }
  }

  // Calls `f(packet)` for each waiting packet and returns how many there were.
  template <class F>
  int poll(F&& f) {
    const int n = ::recvmmsg(socket_.fd(), messages_.data(), kBatch, MSG_DONTWAIT, nullptr);
    for (int i = 0; i < n; ++i) {
      const auto k = static_cast<std::size_t>(i);
      f(std::span<const std::byte>(buffers_[k].data(), messages_[k].msg_len));
    }
    return n < 0 ? 0 : n;
  }

  // Requests must leave from the socket that reads the feed: the reply comes back
  // to whichever socket asked.
  UdpSocket& request_socket() { return socket_; }

  static constexpr const char* kName = "socket";

 private:
  static constexpr std::size_t kBatch = 16;
  UdpSocket socket_;
  std::array<std::array<std::byte, 2048>, kBatch> buffers_;
  std::array<iovec, kBatch> iov_;
  std::array<mmsghdr, kBatch> messages_;
};

}  // namespace net
