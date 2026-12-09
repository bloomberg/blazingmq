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

#ifndef INCLUDED_BMQP_BLOBPOOL
#define INCLUDED_BMQP_BLOBPOOL

//@PURPOSE: Provide a blob pool owning its blob buffer factory.
//
//@CLASSES:
//  bmqp::BlobPool: blob pool owning its blob buffer factory.
//
//@DESCRIPTION:
//

// BDE
#include <bdlbb_blob.h>
#include <bdlbb_pooledblobbufferfactory.h>
#include <bdlcc_sharedobjectpool.h>
#include <bsl_memory.h>
#include <bslma_allocator.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_blockgrowth.h>
#include <bsls_keyword.h>

namespace BloombergLP {
namespace bmqp {

// ==============
// class BlobPool
// ==============

/// @brief Pool of shared pointers to blobs, owning its blob buffer factory.
class BlobPool {
  public:
    // PUBLIC TYPES

    /// Pool of shared pointers to blobs.
    typedef bdlcc::SharedObjectPool<
        bdlbb::Blob,
        bdlcc::ObjectPoolFunctors::DefaultCreator,
        bdlcc::ObjectPoolFunctors::RemoveAll<bdlbb::Blob> >
        PoolType;

  private:
    // DATA

    /// Buffer factory used by the blobs of `d_blobSpPool`.
    bdlbb::PooledBlobBufferFactory d_bufferFactory;

    /// Pool of shared pointers to blobs.
    PoolType d_blobSpPool;

  private:
    // NOT IMPLEMENTED
    BlobPool(const BlobPool&) BSLS_KEYWORD_DELETED;
    BlobPool& operator=(const BlobPool&) BSLS_KEYWORD_DELETED;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(BlobPool, bslma::UsesBslmaAllocator)

    // CREATORS

    /// @brief Create a blob pool with blob buffers of `bufferSize` bytes,
    ///        whose memory grows geometrically.
    ///
    /// @param bufferSize The size of each blob buffer, in bytes.
    /// @param allocator  The allocator to use, or the default one if null.
    explicit BlobPool(int bufferSize, bslma::Allocator* allocator = 0);

    /// @brief Create a blob pool with blob buffers of `bufferSize` bytes.
    ///
    /// @param bufferSize     The size of each blob buffer, in bytes.
    /// @param growthStrategy The growth strategy of the blob buffer memory.
    /// @param allocator      The allocator to use, or the default one if
    ///                       null.
    BlobPool(int                         bufferSize,
             bsls::BlockGrowth::Strategy growthStrategy,
             bslma::Allocator*           allocator = 0);

    // MANIPULATORS

    /// @brief Return the pool of shared pointers to blobs.
    PoolType* blobSpPool();

    /// @brief Return the blob buffer factory.
    bdlbb::BlobBufferFactory* bufferFactory();

    /// @brief Return an empty blob from the pool.
    ///
    /// @return A shared pointer to the blob, which goes back to the pool
    ///         when the last reference is released.
    bsl::shared_ptr<bdlbb::Blob> getBlob();
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// --------------
// class BlobPool
// --------------

inline bsl::shared_ptr<bdlbb::Blob> BlobPool::getBlob()
{
    return d_blobSpPool.getObject();
}

}  // close package namespace
}  // close enterprise namespace

#endif
