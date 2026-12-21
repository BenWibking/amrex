#include <AMReX_OnNodeComm.H>

#ifdef AMREX_USE_ON_NODE_COMM

#include <AMReX.H>
#include <AMReX_Arena.H>
#include <AMReX_GpuDevice.H>
#include <AMReX_ParallelContext.H>
#include <AMReX_ParallelDescriptor.H>
#include <AMReX_ParmParse.H>
#include <AMReX_Print.H>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <new>
#include <string>

namespace amrex::OnNodeComm {

namespace {

#ifdef AMREX_USE_CUDA
    using ipcHandle_t = cudaIpcMemHandle_t;
    using event_t = cudaEvent_t;
#else
    using ipcHandle_t = hipIpcMemHandle_t;
    using event_t = hipEvent_t;
#endif

    constexpr int max_segments = 256;
    // Messages per sender and receiver that may be posted and not yet released.
    constexpr std::uint64_t ring_size = 1024;
    // The next three limits keep the number of unreleased messages below
    // ring_size, so that postSend never finds the ring full. A sender waits in
    // endExchange while it has too many unreleased buffers. The receiver gets
    // to release them because it makes the same calls in the same order, and
    // holds back only the last few.
    constexpr int max_exchanges = 512;     // started and not finished
    constexpr std::size_t max_send_frees = 16; // of finished exchanges
    constexpr std::size_t max_async_releases = 4;
    static_assert(max_exchanges + max_send_frees < ring_size);

    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

    struct Segment { ipcHandle_t handle; std::size_t size; };

    // Written by the sender, except for `released`.
    struct Slot {
        alignas(64) std::atomic<std::uint64_t> posted;
        int segment;
        std::size_t offset;
        std::size_t nbytes;
        alignas(64) std::atomic<std::uint64_t> released;
    };

    // Each rank's part of the shared memory: a Header, followed by ring_size
    // Slots for each receiving rank on the node.
    struct alignas(64) Header { Segment segments[max_segments]; };

    struct Peer {
        int node_rank = -1; // -1 if not a peer
        std::uint64_t nsent = 0;
        std::uint64_t nreceived = 0;
        Vector<char const*> mapped; // the peer's segments
    };

    struct LocalSegment {
        char* p;
        std::size_t size;
        std::map<std::size_t,std::size_t> free; // offset and size
    };

    struct AsyncRelease { event_t event; Vector<Message> messages; };
    struct SendFree { char* p; Vector<Message> messages; };

    struct State {
        MPI_Comm comm = MPI_COMM_NULL;
        MPI_Win win = MPI_WIN_NULL;
        int nprocs = 1;
        int myproc = 0;
        Vector<char*> base; // shared memory of each rank on the node
        Vector<Peer> peers; // indexed by global rank
        Vector<LocalSegment> segments;
        std::map<char*,std::pair<int,std::size_t>> busy; // segment and size
        std::deque<AsyncRelease> async_releases;
        std::deque<SendFree> send_frees;
        Vector<event_t> event_pool;
        int nexchanges = 0;
    };

    std::unique_ptr<State> state;
    bool is_enabled = false;
    Long max_bytes = Long(2)*1024*1024;
    Long segment_size = Long(64)*1024*1024;

    Header& header (int node_rank)
    {
        return *reinterpret_cast<Header*>(state->base[node_rank]);
    }

    Slot& slot (int sender, int receiver, std::uint64_t seq)
    {
        auto* p = reinterpret_cast<Slot*>(state->base[sender] + sizeof(Header));
        return p[std::uint64_t(receiver)*ring_size + (seq-1)%ring_size];
    }

    bool is_released (Message const& m)
    {
        int const receiver = state->peers[m.rank].node_rank;
        return slot(state->myproc, receiver, m.seq).released.load(std::memory_order_acquire) >= m.seq;
    }

    // Returns false if the memory cannot be allocated or exported.
    bool add_segment (std::size_t nbytes)
    {
        auto const n = static_cast<int>(state->segments.size());
        if (n >= max_segments) { return false; }
        void* p = nullptr;
        if (AMREX_HIP_OR_CUDA(hipMalloc(&p, nbytes) != hipSuccess,
                              cudaMalloc(&p, nbytes) != cudaSuccess)) { return false; }
        auto& seg = header(state->myproc).segments[n];
        if (AMREX_HIP_OR_CUDA(hipIpcGetMemHandle(&seg.handle, p) != hipSuccess,
                              cudaIpcGetMemHandle(&seg.handle, p) != cudaSuccess))
        {
            AMREX_HIP_OR_CUDA((void)hipFree(p);, (void)cudaFree(p);)
            return false;
        }
        seg.size = nbytes;
        // Peers read this only after they receive a message in the segment.
        state->segments.push_back(LocalSegment{.p = static_cast<char*>(p), .size = nbytes,
                                               .free = {{std::size_t(0), nbytes}}});
        return true;
    }

    char* alloc_in_segment (int is, std::size_t nbytes)
    {
        auto& seg = state->segments[is];
        for (auto it = seg.free.begin(); it != seg.free.end(); ++it) {
            auto const [offset, size] = *it;
            if (size >= nbytes) {
                seg.free.erase(it);
                if (size > nbytes) { seg.free[offset+nbytes] = size-nbytes; }
                char* p = seg.p + offset;
                state->busy[p] = {is, nbytes};
                return p;
            }
        }
        return nullptr;
    }

    void dealloc (char* p)
    {
        auto it = state->busy.find(p);
        AMREX_ALWAYS_ASSERT(it != state->busy.end());
        auto const [is, nbytes] = it->second;
        state->busy.erase(it);
        auto& seg = state->segments[is];
        auto cur = seg.free.emplace(std::size_t(p-seg.p), nbytes).first;
        if (auto next = std::next(cur);
            next != seg.free.end() && cur->first + cur->second == next->first)
        {
            cur->second += next->second;
            seg.free.erase(next);
        }
        if (cur != seg.free.begin()) {
            auto prev = std::prev(cur);
            if (prev->first + prev->second == cur->first) {
                prev->second += cur->second;
                seg.free.erase(cur);
            }
        }
    }

    // Returns nullptr on failure.
    char const* map_segment (Peer& peer, int is)
    {
        if (std::cmp_less_equal(peer.mapped.size(), is)) { peer.mapped.resize(is+1, nullptr); }
        if (peer.mapped[is] == nullptr) {
            void* p = nullptr;
            auto handle = header(peer.node_rank).segments[is].handle;
            if (AMREX_HIP_OR_CUDA(
                    hipIpcOpenMemHandle(&p, handle, hipIpcMemLazyEnablePeerAccess) != hipSuccess,
                    cudaIpcOpenMemHandle(&p, handle, cudaIpcMemLazyEnablePeerAccess) != cudaSuccess))
            {
                return nullptr;
            }
            peer.mapped[is] = static_cast<char const*>(p);
        }
        return peer.mapped[is];
    }

    void finish_async_release ()
    {
        auto& r = state->async_releases.front();
        for (auto const& m : r.messages) { release(m); }
        state->event_pool.push_back(r.event);
        state->async_releases.pop_front();
    }

    // Map every peer's first segment and read a value from it.
    void find_peers (Vector<int> const& global_ranks)
    {
        constexpr int magic = 0x414d5265;
        int const nprocs = state->nprocs;
        int const myproc = state->myproc;

        int all_ok = add_segment(segment_size);
        if (all_ok) {
            int const v = magic + myproc;
            // Small copies from pageable memory can return before the data are on
            // the device, so synchronize before the peers read them.
            all_ok = AMREX_HIP_OR_CUDA(
                hipMemcpy(state->segments[0].p, &v, sizeof(int), hipMemcpyHostToDevice) == hipSuccess
                    && hipStreamSynchronize(nullptr) == hipSuccess,
                cudaMemcpy(state->segments[0].p, &v, sizeof(int), cudaMemcpyHostToDevice) == cudaSuccess
                    && cudaStreamSynchronize(nullptr) == cudaSuccess);
        }
        Vector<int> exported(nprocs);
        BL_MPI_REQUIRE(MPI_Allgather(&all_ok, 1, MPI_INT, exported.data(), 1, MPI_INT, state->comm));

        Vector<int> ok(nprocs, 0);
        for (int i = 0; i < nprocs; ++i) {
            if (i == myproc || !all_ok || !exported[i]) { continue; }
            Peer& peer = state->peers[global_ranks[i]];
            peer.node_rank = i;
            if (char const* p = map_segment(peer, 0)) {
                int v = 0;
                bool const copied = AMREX_HIP_OR_CUDA(
                    hipMemcpy(&v, p, sizeof(int), hipMemcpyDeviceToHost) == hipSuccess,
                    cudaMemcpy(&v, p, sizeof(int), cudaMemcpyDeviceToHost) == cudaSuccess);
                ok[i] = copied && v == magic + i;
            }
        }
        Vector<int> ok_t(nprocs);
        BL_MPI_REQUIRE(MPI_Alltoall(ok.data(), 1, MPI_INT, ok_t.data(), 1, MPI_INT, state->comm));

        int npeers = 0;
        for (int i = 0; i < nprocs; ++i) {
            if (ok[i] && ok_t[i]) {
                ++npeers;
            } else {
                state->peers[global_ranks[i]].node_rank = -1;
            }
        }
        // Errors above are not fatal, and must not show up in later calls.
        AMREX_HIP_OR_CUDA((void)hipGetLastError();, (void)cudaGetLastError();)

        int counts[2] = {npeers, npeers - (nprocs-1)};
        ParallelDescriptor::ReduceIntMin(counts, 2);
        if (amrex::Verbose()) {
            amrex::Print() << "On-node GPU communication without MPI: at least "
                           << counts[0] << " peers per rank\n";
        }
        if (counts[1] < 0 && ParallelDescriptor::IOProcessor()) {
            amrex::Warning("amrex.on_node_comms: GPU IPC does not work between some ranks on the same node. They use MPI.");
        }
    }

    void Finalize ()
    {
        if (!state) { return; }
        is_enabled = false;
        Gpu::streamSynchronizeAll();
        while (!state->async_releases.empty()) { finish_async_release(); }
        BL_MPI_REQUIRE(MPI_Barrier(state->comm));

        for (auto& e : state->event_pool) {
            AMREX_HIP_OR_CUDA(AMREX_HIP_SAFE_CALL(hipEventDestroy(e));,
                              AMREX_CUDA_SAFE_CALL(cudaEventDestroy(e));)
        }
        for (auto& peer : state->peers) {
            for (auto const* p : peer.mapped) {
                if (p) {
                    auto* q = const_cast<char*>(p);
                    AMREX_HIP_OR_CUDA(AMREX_HIP_SAFE_CALL(hipIpcCloseMemHandle(q));,
                                      AMREX_CUDA_SAFE_CALL(cudaIpcCloseMemHandle(q));)
                }
            }
        }
        // Memory must stay allocated until all peers have unmapped it.
        BL_MPI_REQUIRE(MPI_Barrier(state->comm));
        for (auto& seg : state->segments) {
            AMREX_HIP_OR_CUDA(AMREX_HIP_SAFE_CALL(hipFree(seg.p));,
                              AMREX_CUDA_SAFE_CALL(cudaFree(seg.p));)
        }
        BL_MPI_REQUIRE(MPI_Win_free(&state->win));
        BL_MPI_REQUIRE(MPI_Comm_free(&state->comm));
        state.reset();
    }
}

void
Initialize ()
{
    bool flag = false;
    ParmParse pp("amrex");
    pp.queryAdd("on_node_comms", flag);
    pp.queryAdd("on_node_comms_max_bytes", max_bytes);
    pp.queryAdd("on_node_comms_segment_size", segment_size);
    if (!flag || state || ParallelDescriptor::NProcs() == 1) { return; }

    if (!ParallelDescriptor::UseGpuAwareMpi() || ParallelDescriptor::TeamSize() > 1) {
        if (ParallelDescriptor::IOProcessor()) {
            amrex::Warning("amrex.on_node_comms needs GPU-aware MPI and no MPI teams. It is ignored.");
        }
        return;
    }
    segment_size = std::max(segment_size, Long(2)*1024*1024);

    state = std::make_unique<State>();
    state->peers.resize(ParallelDescriptor::NProcs());

#if defined(OPEN_MPI)
    int split_type = OMPI_COMM_TYPE_NODE;
#else
    int split_type = MPI_COMM_TYPE_SHARED;
#endif
    BL_MPI_REQUIRE(MPI_Comm_split_type(ParallelDescriptor::Communicator(), split_type, 0,
                                       MPI_INFO_NULL, &state->comm));
    MPI_Comm_size(state->comm, &state->nprocs);
    MPI_Comm_rank(state->comm, &state->myproc);

    int const nprocs = state->nprocs;
    int const myglobal = ParallelDescriptor::MyProc();
    Vector<int> global_ranks(nprocs);
    BL_MPI_REQUIRE(MPI_Allgather(&myglobal, 1, MPI_INT, global_ranks.data(), 1, MPI_INT,
                                 state->comm));

    std::size_t const nslots = std::size_t(nprocs)*ring_size;
    std::size_t const nbytes = sizeof(Header) + nslots*sizeof(Slot);
    char* p = nullptr;
    BL_MPI_REQUIRE(MPI_Win_allocate_shared(static_cast<MPI_Aint>(nbytes), 1, MPI_INFO_NULL,
                                           state->comm, &p, &state->win));
    state->base.resize(nprocs);
    for (int i = 0; i < nprocs; ++i) {
        MPI_Aint sz;
        int disp;
        BL_MPI_REQUIRE(MPI_Win_shared_query(state->win, i, &sz, &disp, &state->base[i]));
        AMREX_ALWAYS_ASSERT(reinterpret_cast<std::uintptr_t>(state->base[i]) % 64 == 0);
    }
    new (p) Header{};
    for (std::size_t i = 0; i < nslots; ++i) {
        new (p + sizeof(Header) + i*sizeof(Slot)) Slot{};
    }
    BL_MPI_REQUIRE(MPI_Barrier(state->comm));

    find_peers(global_ranks);

    is_enabled = true;
    amrex::ExecOnFinalize(Finalize);
}

bool
enabled () noexcept
{
    return is_enabled;
}

bool
setEnabled (bool flag)
{
    AMREX_ALWAYS_ASSERT(!state || state->nexchanges == 0);
    return std::exchange(is_enabled, flag && state);
}

bool
isPeer (int rank) noexcept
{
    return is_enabled && state->peers[rank].node_rank >= 0;
}

bool
useFor (int rank, std::size_t nbytes) noexcept
{
    return nbytes > 0 && std::cmp_less_equal(nbytes, max_bytes) && isPeer(rank);
}

char*
alloc (std::size_t nbytes)
{
    nbytes = Arena::align(std::max(nbytes, std::size_t(1)));
    progress();
    for (int is = 0; std::cmp_less(is, state->segments.size()); ++is) {
        if (char* p = alloc_in_segment(is, nbytes)) { return p; }
    }
    auto const size = std::max(nbytes, static_cast<std::size_t>(segment_size));
    if (!add_segment(size)) {
        The_Arena()->freeUnused();
        if (!add_segment(size)) {
            amrex::Abort("OnNodeComm: failed to allocate " + std::to_string(size)
                         + " bytes of GPU memory for send buffers. Try a smaller amrex.the_arena_init_size or amrex.on_node_comms=0.");
        }
    }
    return alloc_in_segment(static_cast<int>(state->segments.size())-1, nbytes);
}

void
beginExchange ()
{
    if (++state->nexchanges > max_exchanges) {
        amrex::Abort("OnNodeComm: too many unfinished FillBoundary_nowait calls. Use amrex.on_node_comms=0.");
    }
}

void
endExchange ()
{
    --state->nexchanges;
    unsigned counter = 0;
    progress();
    while (state->send_frees.size() > max_send_frees) { relax(counter); }
}

Message
postSend (int rank, char const* p, std::size_t nbytes)
{
    auto it = state->busy.upper_bound(const_cast<char*>(p));
    AMREX_ASSERT(it != state->busy.begin());
    --it;
    int const is = it->second.first;

    Peer& peer = state->peers[rank];
    Message m{.rank = rank, .seq = ++peer.nsent};
    Slot& s = slot(state->myproc, peer.node_rank, m.seq);
    AMREX_ALWAYS_ASSERT(m.seq <= ring_size ||
                        s.released.load(std::memory_order_acquire) == m.seq - ring_size);
    s.segment = is;
    s.offset = static_cast<std::size_t>(p - state->segments[is].p);
    s.nbytes = nbytes;
    s.posted.store(m.seq, std::memory_order_release);
    return m;
}

Message
postRecv (int rank)
{
    return Message{.rank = rank, .seq = ++(state->peers[rank].nreceived)};
}

char const*
test (Message const& m, std::size_t nbytes)
{
    Peer& peer = state->peers[m.rank];
    Slot& s = slot(peer.node_rank, state->myproc, m.seq);
    if (s.posted.load(std::memory_order_acquire) != m.seq) { return nullptr; }
    if (s.nbytes != nbytes) {
        amrex::Abort("OnNodeComm: received a message of the wrong size");
    }
    char const* p = map_segment(peer, s.segment);
    if (p == nullptr) { amrex::Abort("OnNodeComm: failed to map a peer's GPU memory"); }
    return p + s.offset;
}

void
release (Message const& m)
{
    Slot& s = slot(state->peers[m.rank].node_rank, state->myproc, m.seq);
    s.released.store(m.seq, std::memory_order_release);
}

void
releaseAsync (Vector<Message> const& ms)
{
    if (ms.empty()) { return; }
    event_t e;
    if (state->event_pool.empty()) {
        AMREX_HIP_OR_CUDA(
            AMREX_HIP_SAFE_CALL(hipEventCreateWithFlags(&e, hipEventDisableTiming));,
            AMREX_CUDA_SAFE_CALL(cudaEventCreateWithFlags(&e, cudaEventDisableTiming));)
    } else {
        e = state->event_pool.back();
        state->event_pool.pop_back();
    }
    AMREX_HIP_OR_CUDA(AMREX_HIP_SAFE_CALL(hipEventRecord(e, Gpu::gpuStream()));,
                      AMREX_CUDA_SAFE_CALL(cudaEventRecord(e, Gpu::gpuStream()));)
    state->async_releases.push_back(AsyncRelease{.event = e, .messages = ms});
    while (state->async_releases.size() > max_async_releases) {
        auto const& oldest = state->async_releases.front().event;
        AMREX_HIP_OR_CUDA(AMREX_HIP_SAFE_CALL(hipEventSynchronize(oldest));,
                          AMREX_CUDA_SAFE_CALL(cudaEventSynchronize(oldest));)
        finish_async_release();
    }
}

void
freeAfterRelease (char* p, Vector<Message> const& ms)
{
    state->send_frees.push_back(SendFree{.p = p, .messages = ms});
}

void
progress ()
{
    while (!state->async_releases.empty()) {
        auto const& e = state->async_releases.front().event;
        auto const r = AMREX_HIP_OR_CUDA(hipEventQuery(e), cudaEventQuery(e));
        if (r == AMREX_HIP_OR_CUDA(hipErrorNotReady, cudaErrorNotReady)) { break; }
        AMREX_GPU_SAFE_CALL(r);
        finish_async_release();
    }
    std::erase_if(state->send_frees, [] (SendFree const& f) {
        if (!std::all_of(f.messages.begin(), f.messages.end(), is_released)) { return false; }
        dealloc(f.p);
        return true;
    });
}

void
relax (unsigned& counter)
{
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
    ++counter;
    if (counter % 64 == 0) { progress(); }
    if (counter % 1024 == 0) {
        // The peer might be waiting for this rank to make progress in MPI.
        int flag;
        BL_MPI_REQUIRE(MPI_Iprobe(MPI_ANY_SOURCE, MPI_ANY_TAG, ParallelContext::CommunicatorSub(),
                                  &flag, MPI_STATUS_IGNORE));
    }
}

}

#endif
