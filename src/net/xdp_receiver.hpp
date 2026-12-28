// Receives the feed through AF_XDP: the driver writes packets into memory shared
// with this process, and we read them without a system call.
//
// Needs root, because it loads a program into the kernel. On a virtual or Wi-Fi
// interface the kernel still copies each packet once; network cards with
// zero-copy drivers write straight into our memory.
#pragma once

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <linux/if_link.h>
#include <net/if.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <sys/mman.h>
#include <xdp/xsk.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <system_error>

#include "itch.hpp"
#include "net/udp.hpp"

namespace net {

class XdpReceiver {
 public:
  XdpReceiver(const std::string& interface, const std::string& local_ip, const Endpoints& ep,
              const std::string& bpf_object) {
    // A real switch only forwards multicast to ports that asked for it, so join
    // the groups even though this socket never reads the feed.
    socket_.bind("0.0.0.0", ep.feed_port);
    socket_.join(ep.group_a, local_ip);
    socket_.join(ep.group_b, local_ip);
    try {
      open(interface, bpf_object);
    } catch (...) {
      close();
      throw;
    }
  }
  ~XdpReceiver() { close(); }
  XdpReceiver(const XdpReceiver&) = delete;
  XdpReceiver& operator=(const XdpReceiver&) = delete;

  template <class F>
  int poll(F&& f) {
    std::uint32_t rx = 0;
    const std::uint32_t n = xsk_ring_cons__peek(&rx_, kBatch, &rx);
    if (n == 0) return 0;
    std::uint32_t fill = 0;
    // As many buffers go back as came out, so there is always room.
    const std::uint32_t reserved = xsk_ring_prod__reserve(&fill_, n, &fill);
    for (std::uint32_t i = 0; i < n; ++i) {
      const xdp_desc* d = xsk_ring_cons__rx_desc(&rx_, rx + i);
      const auto* frame =
          static_cast<const std::byte*>(xsk_umem__get_data(memory_, d->addr));
      // The filter only lets through IPv4 without options, so offsets are fixed.
      constexpr std::size_t kHeaders = 14 + sizeof(iphdr) + sizeof(udphdr);
      if (d->len > kHeaders) {
        const std::size_t udp_len =
            itch::load_be<std::uint16_t>(frame + 14 + sizeof(iphdr) + 4) - sizeof(udphdr);
        if (udp_len <= d->len - kHeaders) f(std::span(frame + kHeaders, udp_len));
      }
      if (i < reserved) *xsk_ring_prod__fill_addr(&fill_, fill + i) = d->addr;
    }
    xsk_ring_prod__submit(&fill_, reserved);
    xsk_ring_cons__release(&rx_, n);
    return static_cast<int>(n);
  }

  // Replies are addressed to the feed port, so the filter catches them as well.
  UdpSocket& request_socket() { return socket_; }

  static constexpr const char* kName = "af_xdp";

 private:
  static constexpr std::uint32_t kBatch = 16;
  static constexpr std::uint32_t kFrames = 4096;
  static constexpr std::size_t kMemory = std::size_t{kFrames} * XSK_UMEM__DEFAULT_FRAME_SIZE;

  static void check(int result, const char* what) {
    if (result < 0) throw std::system_error(-result, std::generic_category(), what);
  }

  void open(const std::string& interface, const std::string& bpf_object) {
    index_ = if_nametoindex(interface.c_str());
    if (index_ == 0) throw std::system_error(errno, std::generic_category(), interface);

    memory_ = ::mmap(nullptr, kMemory, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (memory_ == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap");
    xsk_umem_config memory_config{};
    memory_config.fill_size = kFrames;
    memory_config.comp_size = XSK_RING_CONS__DEFAULT_NUM_DESCS;
    memory_config.frame_size = XSK_UMEM__DEFAULT_FRAME_SIZE;
    check(xsk_umem__create(&umem_, memory_, kMemory, &fill_, &completion_, &memory_config),
          "xsk_umem__create");

    xsk_socket_config config{};
    config.rx_size = kFrames;
    config.tx_size = 0;
    config.libxdp_flags = XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD;  // we load our own filter
    config.bind_flags = XDP_COPY;
    check(xsk_socket__create(&xsk_, interface.c_str(), 0, umem_, &rx_, nullptr, &config),
          "xsk_socket__create");

    std::uint32_t at = 0;
    if (xsk_ring_prod__reserve(&fill_, kFrames, &at) != kFrames)
      throw std::runtime_error("cannot fill the AF_XDP receive ring");
    for (std::uint32_t i = 0; i < kFrames; ++i)
      *xsk_ring_prod__fill_addr(&fill_, at + i) = std::uint64_t{i} * XSK_UMEM__DEFAULT_FRAME_SIZE;
    xsk_ring_prod__submit(&fill_, kFrames);

    object_ = bpf_object__open_file(bpf_object.c_str(), nullptr);
    if (!object_) throw std::system_error(errno, std::generic_category(), bpf_object);
    check(bpf_object__load(object_), "bpf_object__load");
    check(xsk_socket__update_xskmap(xsk_, bpf_object__find_map_fd_by_name(object_, "sockets")),
          "xsk_socket__update_xskmap");
    const int program = bpf_program__fd(bpf_object__find_program_by_name(object_, "feed_filter"));
    check(bpf_xdp_attach(static_cast<int>(index_), program, XDP_FLAGS_DRV_MODE, nullptr),
          "bpf_xdp_attach");
    attached_ = true;
  }

  void close() {
    if (attached_) bpf_xdp_detach(static_cast<int>(index_), XDP_FLAGS_DRV_MODE, nullptr);
    if (xsk_) xsk_socket__delete(xsk_);
    if (umem_) xsk_umem__delete(umem_);
    if (object_) bpf_object__close(object_);
    if (memory_ != MAP_FAILED) ::munmap(memory_, kMemory);
  }

  unsigned index_ = 0;
  void* memory_ = MAP_FAILED;
  xsk_umem* umem_ = nullptr;
  xsk_socket* xsk_ = nullptr;
  UdpSocket socket_;
  bpf_object* object_ = nullptr;
  bool attached_ = false;
  xsk_ring_prod fill_{};
  xsk_ring_cons completion_{};
  xsk_ring_cons rx_{};
};

}  // namespace net
