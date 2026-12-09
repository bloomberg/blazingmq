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

#include <bmqscm_version.h>

// BDE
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

}  // close package namespace
}  // close enterprise namespace
