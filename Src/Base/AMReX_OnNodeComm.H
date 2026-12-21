#ifndef AMREX_ON_NODE_COMM_H_
#define AMREX_ON_NODE_COMM_H_
#include <AMReX_Config.H>

/**
 * \file AMReX_OnNodeComm.H
 * \brief GPU messages between MPI ranks on the same node without MPI.
 *
 * The sender packs into device memory that its peers have mapped with GPU
 * IPC, and posts a descriptor in shared memory. The receiver reads the
 * sender's buffer directly and then releases it. Enabled with
 * `amrex.on_node_comms=1`. MPI is used to set this up, for messages between
 * nodes, for messages larger than `amrex.on_node_comms_max_bytes`, and between
 * ranks for which GPU IPC does not work.
 */

#if defined(AMREX_USE_MPI) && (defined(AMREX_USE_CUDA) || defined(AMREX_USE_HIP))
#define AMREX_USE_ON_NODE_COMM 1
#endif

#ifdef AMREX_USE_ON_NODE_COMM

#include <AMReX_GpuTypes.H>
#include <AMReX_INT.H>
#include <AMReX_Vector.H>

#include <cstddef>
#include <cstdint>

namespace amrex::OnNodeComm
{
    //! Message number `seq` (starting from 1) between this rank and `rank` (global).
    struct Message {
        int rank;
        std::uint64_t seq;
    };

    //! Collective. Called by amrex::Initialize.
    void Initialize ();

    //! Are on-node messages currently used?
    [[nodiscard]] bool enabled () noexcept;

    /**
     * \brief Turn on-node messages on or off at run time and return the old setting.
     *
     * All ranks must make the same call at the same point, with no
     * communication in progress. This has no effect unless the run was
     * started with `amrex.on_node_comms=1`.
     */
    bool setEnabled (bool flag);

    /// \cond DOXYGEN_IGNORE

    //! Can this rank exchange on-node messages with global rank `rank`? Symmetric.
    [[nodiscard]] bool isPeer (int rank) noexcept;

    //! Does a message of this size to or from `rank` go without MPI? Symmetric.
    [[nodiscard]] bool useFor (int rank, std::size_t nbytes) noexcept;

    //! Allocate a send buffer visible to the peers.
    [[nodiscard]] char* alloc (std::size_t nbytes);

    //! Start and finish of an exchange that has on-node messages.
    void beginExchange ();
    void endExchange ();

    //! Post a message in memory from alloc(). Its data must be complete.
    [[nodiscard]] Message postSend (int rank, char const* p, std::size_t nbytes);

    //! Reserve the next message from `rank`.
    [[nodiscard]] Message postRecv (int rank);

    //! Address of the message's data, or nullptr if it has not been posted yet.
    [[nodiscard]] char const* test (Message const& m, std::size_t nbytes);

    //! The receiver no longer reads the message.
    void release (Message const& m);

    //! Same, once the work now in the current GPU stream has completed.
    void releaseAsync (Vector<Message> const& ms);

    //! Free a send buffer once all its messages are released.
    void freeAfterRelease (char* p, Vector<Message> const& ms);

    //! Keep communication going. To be called in loops that wait for messages.
    void progress ();

    //! One step of waiting: pause, call progress(), and now and then enter MPI.
    void relax (unsigned& counter);

    /// \endcond
}

#else

namespace amrex::OnNodeComm
{
    inline void Initialize () {}
    [[nodiscard]] inline bool enabled () noexcept { return false; }
    inline bool setEnabled (bool) { return false; }
}

#endif

#endif
