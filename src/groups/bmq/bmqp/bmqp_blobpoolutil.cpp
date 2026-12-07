// Copyright 2024 Bloomberg Finance L.P.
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

#include <bmqp_blobpoolutil.h>

#include <bmqscm_version.h>

// BDE
#include <bsl_utility.h>
#include <bslma_default.h>
#include <bslmt_lockguard.h>
#include <bsls_assert.h>

namespace BloombergLP {
namespace bmqp {

namespace {
const int k_BLOB_POOL_GROWTH_STRATEGY = 1024;

/// @brief Functor creating blobs that use a given buffer factory.
class BlobCreator {
  private:
    // DATA

    /// Buffer factory used by the created blobs.
    bdlbb::BlobBufferFactory* d_bufferFactory_p;

  public:
    // CREATORS

    /// @brief Create a functor that creates blobs using `bufferFactory`.
    ///
    /// @param bufferFactory The buffer factory for the created blobs.
    explicit BlobCreator(bdlbb::BlobBufferFactory* bufferFactory)
    : d_bufferFactory_p(bufferFactory)
    {
        BSLS_ASSERT_SAFE(d_bufferFactory_p);
    }

    // ACCESSORS

    /// @brief Create a new blob at the `arena` address.
    ///
    /// @param arena     The memory to create the blob in.
    /// @param allocator The allocator used by the blob.
    void operator()(void* arena, bslma::Allocator* allocator) const
    {
        new (arena) bdlbb::Blob(d_bufferFactory_p, allocator);
    }
};

}  // close unnamed namespace

// ------------------
// class BlobPoolUtil
// ------------------

BlobPoolUtil::BlobSpPoolSp
BlobPoolUtil::createBlobPool(bdlbb::BlobBufferFactory* blobBufferFactory_p,
                             bslma::Allocator*         allocator)
{
    // PRECONDITIONS
    BSLS_ASSERT(blobBufferFactory_p);

    bslma::Allocator* alloc = bslma::Default::allocator(allocator);

    return bsl::allocate_shared<BlobSpPool>(alloc,
                                            BlobCreator(blobBufferFactory_p),
                                            k_BLOB_POOL_GROWTH_STRATEGY);
}

// --------------
// class BlobPool
// --------------

BlobPool::BlobPool(int bufferSize, bslma::Allocator* allocator)
: d_bufferFactory(bufferSize, allocator)
, d_blobSpPool(BlobCreator(&d_bufferFactory),
               k_BLOB_POOL_GROWTH_STRATEGY,
               allocator)
{
    // NOTHING
}

BlobPool::BlobPool(int                         bufferSize,
                   bsls::BlockGrowth::Strategy growthStrategy,
                   bslma::Allocator*           allocator)
: d_bufferFactory(bufferSize, growthStrategy, allocator)
, d_blobSpPool(BlobCreator(&d_bufferFactory),
               k_BLOB_POOL_GROWTH_STRATEGY,
               allocator)
{
    // NOTHING
}

BlobPool::PoolType* BlobPool::blobSpPool()
{
    return &d_blobSpPool;
}

bdlbb::BlobBufferFactory* BlobPool::bufferFactory()
{
    return &d_bufferFactory;
}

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

BlobPoolUtil::BlobPoolSp BlobPoolSource::getBlobPool(bsl::string_view name)
{
    const bsl::string key(name, d_allocators.baseAllocator());

    bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK

    BlobPoolMap::const_iterator it = d_blobPools.find(key);
    if (it != d_blobPools.end()) {
        return it->second;  // RETURN
    }

    BlobPoolUtil::BlobPoolSp blobPool = bsl::allocate_shared<BlobPool>(
        d_allocators.get(key),
        static_cast<int>(d_bufferSize),
        bsls::BlockGrowth::BSLS_CONSTANT);
    d_blobPools.emplace(key, blobPool);
    return blobPool;
}

}  // close package namespace
}  // close enterprise namespace
