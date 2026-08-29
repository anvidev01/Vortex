// vortex/ingress_uring.hpp -- Phase 4 deliverable. LINUX ONLY.
//
// STATUS: not compiled or run on the macOS dev box. Build and gate this on the
// Linux target (kernel 6.1+, liburing 2.4+) before trusting a line of it.
//
// Multishot recv over a kernel-provided buffer ring: one submission covers an
// unbounded stream of datagrams. The kernel selects the destination buffer and
// posts one CQE per packet, so the receive loop reads completions out of memory
// it shares with the kernel rather than calling into it per packet.
#pragma once

#if defined(__linux__) && __has_include(<liburing.h>)
#define VTX_HAVE_IO_URING 1

#include <liburing.h>
#include <sys/mman.h>

#include <cstddef>
#include <cstdint>
#include <span>

#include "vortex/platform.hpp"

namespace vtx {

// ─── The syscall question, stated honestly ──────────────────────────────────
// These two modes are NOT the same thing and cannot both be had at once:
//
//   DeferTaskrun  Lowest jitter. Completion work runs when you enter the ring
//                 instead of in softirq context on whatever core took the
//                 interrupt. But it MUST be entered to run that work, so the
//                 loop calls io_uring_get_events() -- one syscall per poll
//                 iteration, amortised over the whole burst it reaps.
//
//   SqPoll        Truly zero syscalls in steady state: a kernel thread polls
//                 the submission queue and posts completions, and you read the
//                 CQ directly. Costs one core burned spinning, permanently.
//
// Pick per deployment. Do not claim both.
enum class PollMode { DeferTaskrun, SqPoll };

struct IngressConfig {
    unsigned  buf_count = 4096;      // power of two
    unsigned  buf_size  = 2048;      // one datagram; no jumbo frames
    unsigned  sq_depth  = 1024;
    unsigned  cq_depth  = 8192;      // size for BURST, not average: CQ overflow
    int       bgid      = 0;         // costs you packets exactly when they matter
    PollMode  mode      = PollMode::DeferTaskrun;
    int       sq_thread_cpu = -1;    // SqPoll: which core the kernel thread owns
};

class UringIngress {
public:
    UringIngress()                               = default;
    UringIngress(const UringIngress&)            = delete;
    UringIngress& operator=(const UringIngress&) = delete;
    ~UringIngress() { close(); }

    // Returns 0 on success, else -errno. Call once, at startup, after pinning.
    [[nodiscard]] int init(int sock, const IngressConfig& cfg) noexcept {
        cfg_ = cfg;

        io_uring_params p{};
        if (cfg.mode == PollMode::SqPoll) {
            p.flags = IORING_SETUP_SQPOLL | IORING_SETUP_CQSIZE;
            p.sq_thread_idle = 2000;
            if (cfg.sq_thread_cpu >= 0) {
                p.flags |= IORING_SETUP_SQ_AFF;
                p.sq_thread_cpu = unsigned(cfg.sq_thread_cpu);
            }
        } else {
            // DEFER_TASKRUN requires SINGLE_ISSUER; the kernel rejects it alone.
            p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN
                    | IORING_SETUP_COOP_TASKRUN  | IORING_SETUP_CQSIZE;
        }
        p.cq_entries = cfg.cq_depth;

        if (const int r = io_uring_queue_init_params(cfg.sq_depth, &ring_, &p); r < 0)
            return r;
        ring_ok_ = true;

        // Registering the fd removes the per-operation fget/fput refcount --
        // an atomic RMW on a shared struct file, on every single receive.
        if (const int r = io_uring_register_files(&ring_, &sock, 1); r < 0) return r;
        fd_registered_ = true;

        // Buffers come from one huge-page arena, not the heap: the NIC writes
        // into these, and a dTLB miss here is a dTLB miss on the packet path.
        const std::size_t bytes = std::size_t(cfg.buf_count) * cfg.buf_size;
        base_ = static_cast<std::byte*>(
            ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_POPULATE, -1, 0));
        if (base_ == MAP_FAILED) {
            // Fail loudly. A silent 4 KiB fallback is a latency regression that
            // nobody notices until production.
            base_ = nullptr;
            return -ENOMEM;
        }
        ::mlock(base_, bytes);
        bytes_ = bytes;

        int err = 0;
        bufs_ = io_uring_setup_buf_ring(&ring_, cfg.buf_count, cfg.bgid, 0, &err);
        if (!bufs_) return err ? err : -ENOMEM;

        const int mask = io_uring_buf_ring_mask(cfg.buf_count);
        for (unsigned i = 0; i < cfg.buf_count; ++i)
            io_uring_buf_ring_add(bufs_, base_ + std::size_t(i) * cfg.buf_size,
                                  cfg.buf_size, static_cast<unsigned short>(i),
                                  mask, static_cast<int>(i));
        io_uring_buf_ring_advance(bufs_, static_cast<int>(cfg.buf_count));

        return arm();
    }

    // Steady-state receive. `sink` sees each datagram in place, in the kernel's
    // buffer, and must consume it before this returns -- the buffer is recycled
    // at the bottom of the loop. Returns the number of CQEs reaped.
    template <class Sink>
    unsigned poll(Sink&& sink) noexcept {
        // With DEFER_TASKRUN the kernel only runs completion work when we enter
        // the ring. Skipping this means the CQ silently stays empty forever --
        // the single most common way this setup "works" but receives nothing.
        if (cfg_.mode == PollMode::DeferTaskrun) io_uring_get_events(&ring_);

        const int mask = io_uring_buf_ring_mask(cfg_.buf_count);
        io_uring_cqe* cqe = nullptr;
        unsigned head = 0, seen = 0, recycled = 0;
        bool more = true;

        io_uring_for_each_cqe(&ring_, head, cqe) {
            ++seen;
            more = (cqe->flags & IORING_CQE_F_MORE) != 0;

            if (cqe->res <= 0) {
                if (cqe->res == -ENOBUFS) ++starved_;   // we out-ran the ring
                else if (cqe->res < 0)    ++errors_;
                continue;
            }
            if (!(cqe->flags & IORING_CQE_F_BUFFER)) { ++errors_; continue; }

            const unsigned bid = cqe->flags >> IORING_CQE_BUFFER_SHIFT;
            std::byte* pkt = base_ + std::size_t(bid) * cfg_.buf_size;

            sink(std::span<const std::byte>{pkt, std::size_t(cqe->res)});
            ++packets_;

            io_uring_buf_ring_add(bufs_, pkt, cfg_.buf_size,
                                  static_cast<unsigned short>(bid), mask,
                                  static_cast<int>(recycled++));
        }

        if (seen)     io_uring_cq_advance(&ring_, seen);
        if (recycled) io_uring_buf_ring_advance(bufs_, static_cast<int>(recycled));

        // F_MORE clear means the multishot receive terminated. Re-arm, or the
        // feed goes quiet and nothing anywhere tells you why.
        if (seen && !more) { ++rearms_; (void)arm(); }
        return seen;
    }

    std::uint64_t packets() const noexcept { return packets_; }
    std::uint64_t starved() const noexcept { return starved_; }
    std::uint64_t errors()  const noexcept { return errors_;  }
    std::uint64_t rearms()  const noexcept { return rearms_;  }

    void close() noexcept {
        if (bufs_) { io_uring_free_buf_ring(&ring_, bufs_, cfg_.buf_count, cfg_.bgid); bufs_ = nullptr; }
        if (fd_registered_) { io_uring_unregister_files(&ring_); fd_registered_ = false; }
        if (ring_ok_) { io_uring_queue_exit(&ring_); ring_ok_ = false; }
        if (base_) { ::munmap(base_, bytes_); base_ = nullptr; }
    }

private:
    [[nodiscard]] int arm() noexcept {
        io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (!sqe) return -EBUSY;
        io_uring_prep_recv_multishot(sqe, 0 /* registered index */, nullptr, 0, 0);
        sqe->flags    |= IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
        sqe->buf_group = static_cast<unsigned short>(cfg_.bgid);
        const int r = io_uring_submit(&ring_);
        return r < 0 ? r : 0;
    }

    io_uring           ring_{};
    io_uring_buf_ring* bufs_{nullptr};
    std::byte*         base_{nullptr};
    std::size_t        bytes_{0};
    IngressConfig      cfg_{};
    bool               ring_ok_{false}, fd_registered_{false};
    std::uint64_t      packets_{0}, starved_{0}, errors_{0}, rearms_{0};
};

}  // namespace vtx

#else
#define VTX_HAVE_IO_URING 0
// Non-Linux: Phase 4 ingress is unavailable. Everything upstream of the
// transport -- wire.hpp, the pool, the ring, the book -- is portable and is
// developed and tested here. That interface boundary is deliberate: it is also
// where AF_XDP or ef_vi would be swapped in on the target.
#endif
