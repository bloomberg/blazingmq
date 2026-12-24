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

#ifndef INCLUDED_BMQP_RECOVERYMESSAGEITERATOR
#define INCLUDED_BMQP_RECOVERYMESSAGEITERATOR

//@PURPOSE: Provide a mechanism to iterate over messages of a 'RECOVERY' event.
//
//@CLASSES:
//  bmqp::RecoveryMessageIterator: iterator over 'RecoveryEvent'.
//
//@DESCRIPTION: 'bmqp::RecoveryMessageIterator' is an iterator-like mechanism
// providing read-only sequential access to messages contained into a
// RecoveryEvent.
//
/// Usage
///-----
// Typical usage of this iterator should follow the following pattern:
//..
//  int rc = 0;
//  while ((rc = recoveryMessageIterator.next()) == 1) {
//    // Use recoveryMessageIterator accessors, such as ..
//    bool isFinal = recoveryMessageIterator.header().isFinalChunk();
//  }
//  if (rc < 0) {
//    // Invalid RecoveryMessage Event
//    BALL_LOG_ERROR_BLOCK {
//        BALL_LOG_OUTPUT_STREAM << "Invalid 'RecoveryEvent' [rc: " << rc
//                               << "]\n";
//        recoveryMessageIterator.dumpBlob(BALL_LOG_OUTPUT_STREAM);
//    }
//  }
//..

// BMQ

#include <bmqp_protocol.h>
#include <bmqp_variablesizemessageiterator.h>

#include <bmqu_blob.h>

// BDE
#include <bdlbb_blob.h>

namespace BloombergLP {
namespace bmqp {

// =============================
// class RecoveryMessageIterator
// =============================

/// An iterator providing read-only sequential access to messages contained
/// into a `RecoveryEvent`.  See `bmqp_variablesizemessageiterator` for the
/// iteration and error-handling contract.
class RecoveryMessageIterator
: public VariableSizeMessageIterator<RecoveryHeader> {
  private:
    // PRIVATE TYPES
    typedef VariableSizeMessageIterator<RecoveryHeader> Base;

  public:
    // CREATORS

    /// Create an invalid instance.  Only valid operations on an invalid
    /// instance are assignment, `reset`, `isValid` and destruction.
    RecoveryMessageIterator();

    /// Initialize a new instance using the specified `blob` and
    /// `eventHeader`.  Behavior is undefined if the `blob` pointer is null,
    /// or the pointed-to blob does not contain enough bytes to fit at least
    /// the `eventHeader`.
    RecoveryMessageIterator(const bdlbb::Blob* blob,
                            const EventHeader& eventHeader);

    // The compiler-generated copy constructor and copy-assignment operator
    // forward to 'Base', which copies the 'BlobObjectProxy' member.

    // ACCESSORS

    /// Load into the specified `position` the starting location of the file
    /// chunk of the storage message currently pointed to by this iterator.
    /// The behavior is undefined unless `position` is not null.  Return
    /// zero on success, non zero value otherwise.
    int loadChunkPosition(bmqu::BlobPosition* position) const;
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// -----------------------------
// class RecoveryMessageIterator
// -----------------------------

// CREATORS
inline RecoveryMessageIterator::RecoveryMessageIterator()
: Base()
{
    // NOTHING
}

inline RecoveryMessageIterator::RecoveryMessageIterator(
    const bdlbb::Blob* blob,
    const EventHeader& eventHeader)
: Base(blob, eventHeader)
{
    // NOTHING
}

// ACCESSORS
inline int
RecoveryMessageIterator::loadChunkPosition(bmqu::BlobPosition* position) const
{
    return loadPayloadPosition(position);
}

}  // close package namespace
}  // close enterprise namespace

#endif
