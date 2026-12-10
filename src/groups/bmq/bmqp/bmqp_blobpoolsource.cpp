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

#include <bmqscm_version.h>

// BDE
#include <bsl_memory.h>
#include <bslmt_lockguard.h>
#include <bsls_assert.h>
#include <bsls_blockgrowth.h>

namespace BloombergLP {
namespace bmqp {

// --------------------
// class BlobPoolSource
// --------------------

BlobPoolSource::BlobPoolSource(size_t bufferSize, bslma::Allocator* allocator)
: d_bufferSize(bufferSize)
, d_mutex()
, d_allocators(allocator)
, d_blobPools(allocator)
{
    BSLS_ASSERT_SAFE(0 < d_bufferSize);
}

BlobPoolSource::~BlobPoolSource()
{
    // Check that no pool or blob is still in use.  Blob buffers shared with
    // blobs outside of the pools are not checked: the buffer factory does
    // not report how many buffers are still in use.
    for (BlobPoolMap::iterator it = d_blobPools.begin();
         it != d_blobPools.end();
         ++it) {
        BSLS_ASSERT_OPT(1 == it->second.use_count() &&
                        "Blob pool outlives its source");

        BSLS_ASSERT_OPT(it->second->blobSpPool()->numObjects() ==
                            it->second->blobSpPool()->numAvailableObjects() &&
                        "Blob outlives its source");
    }
}

bsl::shared_ptr<BlobPool> BlobPoolSource::getBlobPool(bsl::string_view name)
{
    const bsl::string key(name, d_allocators.baseAllocator());

    bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK

    BlobPoolMap::const_iterator it = d_blobPools.find(key);
    if (it != d_blobPools.end()) {
        return it->second;  // RETURN
    }

    bsl::shared_ptr<BlobPool> blobPool = bsl::allocate_shared<BlobPool>(
        d_allocators.get(key),
        static_cast<int>(d_bufferSize),
        bsls::BlockGrowth::BSLS_CONSTANT);
    d_blobPools.emplace(key, blobPool);
    return blobPool;
}

}  // close package namespace
}  // close enterprise namespace
