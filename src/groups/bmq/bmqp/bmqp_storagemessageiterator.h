// Copyright 2015-2023 Bloomberg Finance L.P.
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

#ifndef INCLUDED_BMQP_STORAGEMESSAGEITERATOR
#define INCLUDED_BMQP_STORAGEMESSAGEITERATOR

//@PURPOSE: Provide a mechanism to iterate over messages of a 'STORAGE' event.
//
//@CLASSES:
//  bmqp::StorageMessageIterator: iterator over 'StorageEvent'.
//
//@DESCRIPTION: 'bmqp::StorageMessageIterator' is an iterator-like mechanism
// providing read-only sequential access to messages contained into a
// StorageEvent.
//
/// Usage
///-----
// Typical usage of this iterator should follow the following pattern:
//..
//  int rc = 0;
//  while ((rc = storageMessageIterator.next()) == 1) {
//    // Use storageMessageIterator accessors, such as ..
//    int flags = storageMessageIterator.header().flags();
//  }
//  if (rc < 0) {
//    // Invalid StorageMessage Event
//    BALL_LOG_ERROR_BLOCK {
//        BALL_LOG_OUTPUT_STREAM << "Invalid 'StorageEvent' [rc: " << rc
//                               << "]\n";
//        storageMessageIterator.dumpBlob(BALL_LOG_OUTPUT_STREAM);
//    }
//  }
//..

// BMQ

#include <bmqp_protocol.h>
#include <bmqp_variablesizemessageiterator.h>

#include <bmqu_blob.h>

// BDE
#include <bdlbb_blob.h>
#include <bsls_assert.h>

namespace BloombergLP {
namespace bmqp {

// ============================
// class StorageMessageIterator
// ============================

/// An iterator providing read-only sequential access to messages contained
/// into a `StorageEvent`.  See `bmqp_variablesizemessageiterator` for the
/// iteration and error-handling contract.
class StorageMessageIterator
: public VariableSizeMessageIterator<StorageHeader> {
  private:
    // PRIVATE TYPES
    typedef VariableSizeMessageIterator<StorageHeader> Base;

  public:
    // CREATORS

    /// Create an invalid instance.  Only valid operations on an invalid
    /// instance are assignment, `reset` and `isValid`.
    StorageMessageIterator();

    /// Initialize a new instance using the specified `blob` and
    /// `eventHeader`.  Behavior is undefined if the `blob` pointer is null,
    /// or the pointed-to blob does not contain enough bytes to fit at least
    /// the `eventHeader`.
    StorageMessageIterator(const bdlbb::Blob* blob,
                           const EventHeader& eventHeader);

    // The compiler-generated copy constructor and copy-assignment operator
    // forward to 'Base', which copies the 'BlobObjectProxy' member.

    // ACCESSORS

    /// Load into the specified `position` the starting location of the data
    /// of the storage message currently pointed to by this iterator.  The
    /// behavior is undefined unless `position` is not null.  Return zero on
    /// success, non zero value otherwise.
    int loadDataPosition(bmqu::BlobPosition* position) const;
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// ----------------------------
// class StorageMessageIterator
// ----------------------------

// CREATORS
inline StorageMessageIterator::StorageMessageIterator()
: Base()
{
    // NOTHING
}

inline StorageMessageIterator::StorageMessageIterator(
    const bdlbb::Blob* blob,
    const EventHeader& eventHeader)
: Base(blob, eventHeader)
{
    // NOTHING
}

// ACCESSORS
inline int
StorageMessageIterator::loadDataPosition(bmqu::BlobPosition* position) const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(StorageMessageType::e_UNDEFINED !=
                     header().messageType());

    return loadPayloadPosition(position);
}

}  // close package namespace
}  // close enterprise namespace

#endif
