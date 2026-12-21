// Check that FillBoundary and SumBoundary give the same results bit by bit
// with amrex.on_node_comms=1 as with MPI.

#include <AMReX.H>
#include <AMReX_Geometry.H>
#include <AMReX_MultiFab.H>
#include <AMReX_iMultiFab.H>
#include <AMReX_OnNodeComm.H>
#include <AMReX_ParmParse.H>
#include <AMReX_Print.H>

#include <cmath>
#include <memory>
#include <string>

using namespace amrex;

namespace {

int nfail = 0;

// Integers, so that the sums do not depend on the order. Different in every
// cell, component, box and step. Ghost cells differ too.
template <typename MF>
void init (MF& mf, int step)
{
    using T = typename MF::value_type;
    auto const& ma = mf.arrays();
    ParallelFor(mf, mf.nGrowVect(), mf.nComp(),
    [=] AMREX_GPU_DEVICE (int b, int i, int j, int k, int n) noexcept
    {
        ma[b](i,j,k,n) = T((i+64) + 200*(j+64) + 7*(k+64) + 31*n + 13*b + 101*step);
    });
    Gpu::streamSynchronize();
}

template <typename MF>
Long count_differences (MF const& a, MF const& b)
{
    auto const& aa = a.const_arrays();
    auto const& ba = b.const_arrays();
    auto r = ParReduce(TypeList<ReduceOpSum>{}, TypeList<Long>{}, a, a.nGrowVect(), a.nComp(),
    [=] AMREX_GPU_DEVICE (int bno, int i, int j, int k, int n) noexcept -> GpuTuple<Long>
    {
        return { Long(aa[bno](i,j,k,n) != ba[bno](i,j,k,n)) };
    });
    ParallelDescriptor::ReduceLongSum(r);
    return r;
}

// Run f(mf, step) with MPI and with on-node messages.
template <typename MF, typename F>
void check (std::string const& name, BoxArray const& ba, DistributionMapping const& dm,
            int ncomp, IntVect const& ng, F const& f, int nsteps = 5)
{
    Long nbad = 0;
    for (int step = 0; step < nsteps; ++step) {
        MF a(ba, dm, ncomp, ng), b(ba, dm, ncomp, ng);
        init(a, step);
        init(b, step);
        bool const old = OnNodeComm::setEnabled(false);
        f(a, step);
        OnNodeComm::setEnabled(old);
        f(b, step);
        Gpu::streamSynchronize();
        nbad += count_differences(a, b);
    }
    amrex::Print() << (nbad == 0 ? "  pass  " : "  FAIL  ") << name;
    if (nbad) { amrex::Print() << ": " << nbad << " values differ"; ++nfail; }
    amrex::Print() << "\n";
}

void test (int n_cell, int max_grid_size, std::string const& label)
{
    Box const domain(IntVect(0), IntVect(n_cell-1));
    Geometry const geom(domain, RealBox(AMREX_D_DECL(0.,0.,0.),AMREX_D_DECL(1.,1.,1.)), 0,
                        {AMREX_D_DECL(1,1,0)});
    auto const period = geom.periodicity();
    BoxArray ba(domain);
    ba.maxSize(max_grid_size);
    DistributionMapping const dm(ba);
    amrex::Print() << label << ": " << ba.size() << " boxes\n";

    check<MultiFab>("cell-centered", ba, dm, 1, IntVect(1), [&] (MultiFab& mf, int) {
        mf.FillBoundary(period); });
    check<MultiFab>("4 components, 3 ghost cells", ba, dm, 4, IntVect(3), [&] (MultiFab& mf, int) {
        mf.FillBoundary(1, 2, IntVect(2), period); });
    check<MultiFab>("cross stencil", ba, dm, 1, IntVect(1), [&] (MultiFab& mf, int) {
        mf.FillBoundary(period, true); });
    // Boxes must agree on the nodes they share. Otherwise, the value that
    // FillBoundary puts in a ghost node depends on timing.
    check<MultiFab>("nodal", amrex::convert(ba,IntVect(1)), dm, 2, IntVect(1), [&] (MultiFab& mf, int) {
        mf.OverrideSync(period);
        mf.FillBoundary(period); });
    check<MultiFab>("single-precision buffer", ba, dm, 1, IntVect(1), [&] (MultiFab& mf, int) {
        mf.FillBoundary<float>(period); });
    check<iMultiFab>("iMultiFab", ba, dm, 1, IntVect(2), [&] (iMultiFab& mf, int) {
        mf.FillBoundary(period); });
    check<MultiFab>("SumBoundary", ba, dm, 2, IntVect(2), [&] (MultiFab& mf, int) {
        mf.SumBoundary(period); });
    check<MultiFab>("nodal SumBoundary", amrex::convert(ba,IntVect(1)), dm, 1, IntVect(1),
                    [&] (MultiFab& mf, int) { mf.SumBoundary(period); });

    // Many exchanges without host synchronization. Each step changes the data,
    // so a send buffer that is reused too early gives wrong results.
    check<MultiFab>("no-sync region", ba, dm, 1, IntVect(1), [&] (MultiFab& mf, int) {
        Gpu::NoSyncRegion no_sync;
        for (int it = 0; it < 60; ++it) {
            auto const& ma = mf.arrays();
            ParallelFor(mf, [=] AMREX_GPU_DEVICE (int b, int i, int j, int k) noexcept {
                Real s = ma[b](i-1,j,k) + Real(2.)*ma[b](i+1,j,k) + Real(it);
                ma[b](i,j,k) = s - std::floor(s/Real(65536.))*Real(65536.);
            });
            mf.FillBoundary(period);
        }
    }, 2);

    // Exchanges that overlap and finish in a different order.
    check<MultiFab>("overlapping exchanges", ba, dm, 1, IntVect(1), [&] (MultiFab& mf, int step) {
        constexpr int nmf = 40;
        Vector<std::unique_ptr<MultiFab>> mfs(nmf);
        for (int m = 0; m < nmf; ++m) {
            mfs[m] = std::make_unique<MultiFab>(ba, dm, 1, 1);
            init(*mfs[m], step+m);
            mfs[m]->FillBoundary_nowait(period);
        }
        for (int m = nmf-1; m >= 0; --m) {
            mfs[m]->FillBoundary_finish();
            MultiFab::Saxpy(mf, Real(m+1), *mfs[m], 0, 0, 1, 1);
        }
    }, 2);
}

}

int main (int argc, char* argv[])
{
    amrex::Initialize(argc, argv, true, MPI_COMM_WORLD, [] () {
        ParmParse pp("amrex");
        if (!pp.contains("on_node_comms")) { pp.add("on_node_comms", 1); }
    });
    {
        int n_cell = 64;
        ParmParse pp;
        pp.query("n_cell", n_cell);

        amrex::Print() << "On-node messages are " << (OnNodeComm::enabled() ? "on\n" : "off\n");
        test(n_cell, n_cell/2, "Large boxes");
        test(n_cell, n_cell/8, "Small boxes");
        if (nfail > 0) { amrex::Abort("OnNodeComm test failed"); }
        amrex::Print() << "pass\n";
    }
    amrex::Finalize();
}
