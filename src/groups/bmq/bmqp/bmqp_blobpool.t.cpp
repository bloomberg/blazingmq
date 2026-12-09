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

#include <bmqp_blobpool.h>

// BDE
#include <bdlbb_blob.h>
#include <bsl_memory.h>
#include <bsl_vector.h>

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
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
// ------------------------------------------------------------------------
// BREATHING TEST
//
// Concerns:
//   - A blob from the pool is empty and uses buffers of the specified size.
//   - The buffer factory creates buffers of the specified size.
//   - A blob returned to the pool is available again.
//
// Testing:
//   BlobPool::getBlob
//   BlobPool::blobSpPool
//   BlobPool::bufferFactory
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bmqp::BlobPool pool(k_BUFFER_SIZE, bmqtst::TestHelperUtil::allocator());

    bsl::shared_ptr<bdlbb::Blob> blob = pool.getBlob();
    BMQTST_ASSERT(blob);
    BMQTST_ASSERT_EQ(blob->length(), 0);
    BMQTST_ASSERT_EQ(blob->numBuffers(), 0);

    blob->setLength(k_BUFFER_SIZE + 1);
    BMQTST_ASSERT_EQ(blob->length(), k_BUFFER_SIZE + 1);
    BMQTST_ASSERT_EQ(blob->numDataBuffers(), 2);
    BMQTST_ASSERT_EQ(blob->buffer(0).size(), k_BUFFER_SIZE);

    bdlbb::BlobBuffer buffer;
    pool.bufferFactory()->allocate(&buffer);
    BMQTST_ASSERT_EQ(buffer.size(), k_BUFFER_SIZE);

    bmqp::BlobPool::PoolType* blobSpPool = pool.blobSpPool();
    BMQTST_ASSERT_EQ(blobSpPool->numAvailableObjects(),
                     blobSpPool->numObjects() - 1);

    blob.reset();
    BMQTST_ASSERT_EQ(blobSpPool->numAvailableObjects(),
                     blobSpPool->numObjects());
}

static void test2_blobIsClearedOnRelease()
// ------------------------------------------------------------------------
// BLOB IS CLEARED ON RELEASE
//
// Concerns:
//   - A reused blob holds no data and no buffers.
//
// Testing:
//   BlobPool::getBlob
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BLOB IS CLEARED ON RELEASE");

    bmqp::BlobPool pool(k_BUFFER_SIZE, bmqtst::TestHelperUtil::allocator());

    const size_t k_NUM_BLOBS = 8;

    bsl::vector<bsl::shared_ptr<bdlbb::Blob> > blobs(
        bmqtst::TestHelperUtil::allocator());

    // 1. Get blobs and fill them
    for (size_t i = 0; i < k_NUM_BLOBS; ++i) {
        blobs.emplace_back(pool.getBlob());
        blobs.back()->setLength(static_cast<int>(i + 1) * k_BUFFER_SIZE);
    }

    // 2. Return the blobs to the pool
    blobs.clear();

    // 3. Get blobs again and check that they are empty
    for (size_t i = 0; i < k_NUM_BLOBS; ++i) {
        blobs.emplace_back(pool.getBlob());
        BMQTST_ASSERT_EQ_D(i, blobs.back()->length(), 0);
        BMQTST_ASSERT_EQ_D(i, blobs.back()->numBuffers(), 0);
    }
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    switch (guard.testCase()) {
    case 0:
    case 2: test2_blobIsClearedOnRelease(); break;
    case 1: test1_breathingTest(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
