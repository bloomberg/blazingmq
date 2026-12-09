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

#ifndef INCLUDED_BMQP_BLOBPOOLUTIL
#define INCLUDED_BMQP_BLOBPOOLUTIL

//@PURPOSE: Provide a mechanism to build Blob shared pointer pools compatible
//  with event builders used in BlazingMQ.
//
//@CLASSES:
//  bmqp::BlobPoolUtil: mechanism to build bdlbb::Blob shared pointer pool.
//
//@DESCRIPTION:
//

// BMQ
#include <bmqp_blobpool.h>

// BDE
#include <bdlbb_blob.h>
#include <bsl_memory.h>
#include <bslma_allocator.h>

namespace BloombergLP {
namespace bmqp {

// TODO(678098): remove in the next PR
struct BlobPoolUtil {
    // PUBLIC TYPES

    /// Pool of shared pointers to Blobs
    typedef BlobPool::PoolType BlobSpPool;

    /// Shared pointer to the pool of shared pointers to Blobs
    typedef bsl::shared_ptr<BlobSpPool> BlobSpPoolSp;

    /// Shared pointer to a `BlobPool`
    typedef bsl::shared_ptr<BlobPool> BlobPoolSp;

    // CLASS METHODS

    /// Create a pool of shared pointers to blobs, using the specified
    /// `blobBufferFactory_p`, and return it as a shared pointer.
    /// Use the optionally specified `allocator` for memory allocations.
    static BlobSpPoolSp
    createBlobPool(bdlbb::BlobBufferFactory* blobBufferFactory_p,
                   bslma::Allocator*         allocator = 0);
};

}  // close package namespace
}  // close enterprise namespace

#endif
