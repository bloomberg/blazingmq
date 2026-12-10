// Copyright 2026 Bloomberg Finance L.P.
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <bmqp_blobpoolsource.h>

// BMQ
#include <bmqtst_table.h>
#include <bmqu_memoutstream.h>

// BDE
#include <bdlbb_blob.h>
#include <bsl_iostream.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_string_view.h>
#include <bsl_vector.h>
#include <bslma_newdeleteallocator.h>
#include <bslmt_barrier.h>
#include <bslmt_threadgroup.h>
#include <bsls_timeutil.h>
#include <bsls_types.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                                 CONSTANTS
// ----------------------------------------------------------------------------

static const int k_BUFFER_SIZE = 4096;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

/// @brief Functor getting a blob pool by name from a source and using it.
class BlobPoolSourceTester {
  private:
    // DATA

    /// Source of blob pools.
    bmqp::BlobPoolSource* d_source_p;

    /// Name of the pool to get.
    bsl::string_view d_name;

    /// Barrier to wait on before starting.
    bslmt::Barrier* d_barrier_p;

    /// Pool got from `d_source_p`.
    bsl::shared_ptr<bmqp::BlobPool>* d_pool_sp_p;

  public:
    // CREATORS

    /// @brief Create a functor getting the pool named `name`.
    ///
    /// @param source    The source of blob pools.
    /// @param name      The name of the pool to get.
    /// @param barrier   The barrier to wait on before starting.
    /// @param[out] pool The pool got from the `source`.
    BlobPoolSourceTester(bmqp::BlobPoolSource*            source,
                         bsl::string_view                 name,
                         bslmt::Barrier*                  barrier,
                         bsl::shared_ptr<bmqp::BlobPool>* pool)
    : d_source_p(source)
    , d_name(name)
    , d_barrier_p(barrier)
    , d_pool_sp_p(pool)
    {
        BSLS_ASSERT_OPT(d_source_p);
        BSLS_ASSERT_OPT(d_barrier_p);
        BSLS_ASSERT_OPT(d_pool_sp_p);
    }

    // ACCESSORS

    /// @brief Wait on the barrier, then get the pool and use it, many times.
    void operator()() const
    {
        d_barrier_p->wait();

        *d_pool_sp_p = d_source_p->getBlobPool(d_name);

        for (int i = 0; i < 1000; ++i) {
            // Challenge multithreaded access to d_source_p
            bsl::shared_ptr<bmqp::BlobPool> pool_sp = d_source_p->getBlobPool(
                d_name);

            // Should always get the same pool under the same name
            BSLS_ASSERT_OPT(*d_pool_sp_p == pool_sp);

            bsl::shared_ptr<bdlbb::Blob> blob = pool_sp->getBlob();
            blob->setLength(k_BUFFER_SIZE);
        }
    }
};

/// @brief Functor getting a blob pool by name from a source, then getting
///        blobs from it, filling each and returning it to the pool.
class BlobPoolUser {
  private:
    // DATA

    /// Source of blob pools.
    bmqp::BlobPoolSource* d_source_p;

    /// Name of the pool to get.
    bsl::string_view d_name;

    /// Number of blobs to get.
    size_t d_numBlobs;

    /// Number of bytes to fill each blob with.
    int d_dataSize;

    /// Barrier to wait on before starting.
    bslmt::Barrier* d_barrier_p;

  public:
    // CREATORS

    /// @brief Create a functor using the pool named `name`.
    ///
    /// @param source   The source of blob pools.
    /// @param name     The name of the pool to get.
    /// @param numBlobs The number of blobs to get.
    /// @param dataSize The number of bytes to fill each blob with.
    /// @param barrier  The barrier to wait on before starting.
    BlobPoolUser(bmqp::BlobPoolSource* source,
                 bsl::string_view      name,
                 size_t                numBlobs,
                 int                   dataSize,
                 bslmt::Barrier*       barrier)
    : d_source_p(source)
    , d_name(name)
    , d_numBlobs(numBlobs)
    , d_dataSize(dataSize)
    , d_barrier_p(barrier)
    {
        BSLS_ASSERT_OPT(d_source_p);
        BSLS_ASSERT_OPT(d_barrier_p);
    }

    // ACCESSORS

    /// @brief Get the pool, wait on the barrier, then get, fill and return
    ///        the blobs.
    void operator()() const
    {
        const bsl::shared_ptr<bmqp::BlobPool> pool_sp =
            d_source_p->getBlobPool(d_name);

        d_barrier_p->wait();

        for (size_t i = 0; i < d_numBlobs; ++i) {
            bsl::shared_ptr<bdlbb::Blob> blob = pool_sp->getBlob();
            blob->setLength(d_dataSize);
        }
    }
};

/// @brief Measure the time for `numThreads` threads to get blobs from
///        `numPools` blob pools, fill each and return it to the pool.
///
/// @param results    The table to append the measured results to.
/// @param numThreads The number of threads.
/// @param numPools   The number of pools, shared evenly by the threads.
void benchmarkBlobPools(bmqtst::Table* results,
                        size_t         numThreads,
                        size_t         numPools)
{
    // PRECONDITIONS
    BSLS_ASSERT_OPT(results);
    BSLS_ASSERT_OPT(0 < numPools && numPools <= numThreads);

    const size_t k_NUM_BLOBS_PER_THREAD = 1000000;  // 1M
    const int    k_DATA_SIZE            = 1024;

    bslma::Allocator* alloc = &bslma::NewDeleteAllocator::singleton();

    bmqp::BlobPoolSource source(k_BUFFER_SIZE, alloc);

    bsl::vector<bsl::string> names(alloc);
    for (size_t i = 0; i < numPools; ++i) {
        bmqu::MemOutStream os(alloc);
        os << "pool" << i;
        names.emplace_back(os.str());
    }

    bslmt::Barrier     barrier(numThreads + 1);
    bslmt::ThreadGroup threadGroup(alloc);
    for (size_t i = 0; i < numThreads; ++i) {
        const int rc = threadGroup.addThread(
            BlobPoolUser(&source,
                         names[i % numPools],
                         k_NUM_BLOBS_PER_THREAD,
                         k_DATA_SIZE,
                         &barrier));
        BMQTST_ASSERT_EQ_D(i, rc, 0);
    }

    barrier.wait();
    const bsls::Types::Int64 begin = bsls::TimeUtil::getTimer();
    threadGroup.joinAll();
    const bsls::Types::Int64 end = bsls::TimeUtil::getTimer();

    results->column("Threads").insertValue(
        static_cast<bsls::Types::Uint64>(numThreads));
    results->column("Pools").insertValue(
        static_cast<bsls::Types::Uint64>(numPools));
    results->column("Time per blob per thread, ns")
        .insertValue(static_cast<bsls::Types::Uint64>(end - begin) /
                     k_NUM_BLOBS_PER_THREAD);
}

}  // close unnamed namespace

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
// ------------------------------------------------------------------------
// BREATHING TEST
//
// Concerns:
//   - The same name gives the same pool.
//   - Different names give different pools.
//   - The pools use buffers of the specified size.
//
// Testing:
//   BlobPoolSource::getBlobPool
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bmqp::BlobPoolSource source(k_BUFFER_SIZE,
                                bmqtst::TestHelperUtil::allocator());

    const bsl::shared_ptr<bmqp::BlobPool> poolA = source.getBlobPool("a");
    const bsl::shared_ptr<bmqp::BlobPool> poolB = source.getBlobPool("b");
    BMQTST_ASSERT(poolA);
    BMQTST_ASSERT(poolB);
    BMQTST_ASSERT_NE(poolA, poolB);
    BMQTST_ASSERT_EQ(poolA, source.getBlobPool("a"));
    BMQTST_ASSERT_EQ(poolB, source.getBlobPool("b"));

    bsl::shared_ptr<bdlbb::Blob> blob = poolA->getBlob();
    blob->setLength(1);
    BMQTST_ASSERT_EQ(blob->buffer(0).size(), k_BUFFER_SIZE);
}

static void test2_multithreaded()
// ------------------------------------------------------------------------
// MULTITHREADED
//
// Concerns:
//   - Threads getting a pool by the same name at the same time all get the
//     same pool, and can use it at the same time.
//
// Testing:
//   BlobPoolSource::getBlobPool
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("MULTITHREADED");

    const size_t           k_NUM_THREADS = 8;
    const bsl::string_view k_NAME        = "pool";

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    bmqp::BlobPoolSource source(k_BUFFER_SIZE, alloc);

    bsl::vector<bsl::shared_ptr<bmqp::BlobPool> > pools(k_NUM_THREADS, alloc);

    bslmt::Barrier     barrier(k_NUM_THREADS + 1);
    bslmt::ThreadGroup threadGroup(alloc);
    for (size_t i = 0; i < k_NUM_THREADS; ++i) {
        const int rc = threadGroup.addThread(
            BlobPoolSourceTester(&source, k_NAME, &barrier, &pools[i]));
        BMQTST_ASSERT_EQ_D(i, rc, 0);
    }

    barrier.wait();
    threadGroup.joinAll();

    const bsl::shared_ptr<bmqp::BlobPool> expected = source.getBlobPool(
        k_NAME);
    for (size_t i = 0; i < k_NUM_THREADS; ++i) {
        BMQTST_ASSERT_EQ_D(i, pools[i], expected);
    }
}

static void testN1_benchmark()
// ------------------------------------------------------------------------
// BENCHMARK
//
// Concerns:
//   - Compare the time to get a blob, fill it and return it to the pool
//     when K threads share 1 pool against K threads with 1 pool each.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BENCHMARK");

    bmqtst::Table results(bmqtst::TestHelperUtil::allocator());

    benchmarkBlobPools(&results, 1, 1);
    benchmarkBlobPools(&results, 2, 1);
    benchmarkBlobPools(&results, 4, 1);
    benchmarkBlobPools(&results, 8, 1);
    benchmarkBlobPools(&results, 16, 1);
    benchmarkBlobPools(&results, 1, 1);
    benchmarkBlobPools(&results, 2, 2);
    benchmarkBlobPools(&results, 4, 4);
    benchmarkBlobPools(&results, 8, 8);
    benchmarkBlobPools(&results, 16, 16);

    results.print(bsl::cout);
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    switch (guard.testCase()) {
    case 0:
    case 2: test2_multithreaded(); break;
    case 1: test1_breathingTest(); break;
    case -1: testN1_benchmark(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
