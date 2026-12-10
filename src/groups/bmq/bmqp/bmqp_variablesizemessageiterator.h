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

#ifndef INCLUDED_BMQP_VARIABLESIZEMESSAGEITERATOR
#define INCLUDED_BMQP_VARIABLESIZEMESSAGEITERATOR

//@PURPOSE: Provide an iterator over events made of variable-size messages.
//
//@CLASSES:
//  bmqp::VariableSizeMessageIterator: read-only sequential iterator template
//
//@DESCRIPTION: 'bmqp::VariableSizeMessageIterator<HEADER>' is an
// iterator-like mechanism providing read-only sequential access to the
// messages of an event laid out as:
//..
//  [EventHeader][HEADER][payload][HEADER][payload]...
//..
// where each message starts with a 'HEADER' declaring its own size
// ('headerWords()') and the size of the whole message, header included
// ('messageWords()').
//
// The 'HEADER' type must provide:
//: o 'static const int k_MIN_HEADER_SIZE'
//: o 'int headerWords() const'
//: o 'int messageWords() const'
//
/// Error handling: Logging and Assertion
///-------------------------------------
//: o logging: This iterator will not log anything in case of invalid data:
//:   this is the caller's responsibility to check the return value of
//:   'isValid()' and/or 'next()' and take action (the 'dumpBlob()' method can
//:   be used to print some helpful information).
//: o assertion: When built in SAFE mode, the iterator will assert when
//:   inconsistencies between the blob and the headers are detected.

// BMQ

#include <bmqp_protocol.h>

#include <bmqu_blob.h>
#include <bmqu_blobiterator.h>
#include <bmqu_blobobjectproxy.h>

// BDE
#include <bdlbb_blob.h>
#include <bsl_ostream.h>
#include <bsls_assert.h>
#include <bsls_performancehint.h>

namespace BloombergLP {
namespace bmqp {

// =================================
// class VariableSizeMessageIterator
// =================================

/// An iterator providing read-only sequential access to the variable-size
/// messages of an event, each starting with a `HEADER`.
template <class HEADER>
class VariableSizeMessageIterator {
  private:
    // DATA

    /// Blob iterator pointing to the current message in the blob.
    bmqu::BlobIterator d_blobIter;

    /// Header of the current message
    bmqu::BlobObjectProxy<HEADER> d_header;

    /// How much should we advance in the blob when calling 'next()'.  The
    /// iterator is considered in invalid state if this value is == -1.
    int d_advanceLength;

  private:
    // PRIVATE MANIPULATORS

    /// Make this instance a copy of the specified `src`, that is copy and
    /// adjust each of its members to represent the same object as the one
    /// from `src`.
    void copyFrom(const VariableSizeMessageIterator& src);

  protected:
    // PROTECTED ACCESSORS

    /// Load into the specified `position` the starting location of the
    /// payload, i.e. the bytes following the `HEADER`, of the message
    /// currently pointed to by this iterator.  The behavior is undefined
    /// unless `position` is not null and `isValid` returns true.  Return
    /// zero on success, non zero value otherwise.
    int loadPayloadPosition(bmqu::BlobPosition* position) const;

  public:
    // CREATORS

    /// Create an invalid instance.  Only valid operations on an invalid
    /// instance are assignment, `reset` and `isValid`.
    VariableSizeMessageIterator();

    /// Initialize a new instance using the specified `blob` and
    /// `eventHeader`.  Behavior is undefined if the `blob` pointer is null,
    /// or the pointed-to blob does not contain enough bytes to fit at least
    /// the `eventHeader`.
    VariableSizeMessageIterator(const bdlbb::Blob* blob,
                                const EventHeader& eventHeader);

    /// Copy constructor from the specified `src`.  Needed because
    /// BlobObjectProxy doesn't authorize copy semantic.
    VariableSizeMessageIterator(const VariableSizeMessageIterator& src);

    // MANIPULATORS

    /// Assignment operator from the specified `rhs`.  Needed because
    /// BlobObjectProxy doesn't authorize copy semantic.
    VariableSizeMessageIterator&
    operator=(const VariableSizeMessageIterator& rhs);

    /// Advance to the next message.  Return 1 if the new position is valid
    /// and represent a valid message, 0 if iteration has reached the end of
    /// the event, or < 0 if an error was encountered.  Note that if this
    /// method returns 0, this instance goes in an invalid state, and after
    /// that, only valid operations on this instance are assignment, `reset`
    /// and `isValid`.
    int next();

    /// Reset this instance using the specified `blob` and `eventHeader`.
    /// Behavior is undefined if the `blob` pointer is null, or the
    /// pointed-to blob does not contain enough bytes to fit at least the
    /// `eventHeader`.  Return 0 on success, non-zero value otherwise.
    int reset(const bdlbb::Blob* blob, const EventHeader& eventHeader);

    /// Point this instance to the specified `blob` using the position and
    /// other meta data from the specified `other` instance.  This method is
    /// useful when it is desired to copy `other` instance into this
    /// instance but the blob being held by `other` instance will not
    /// outlive this instance.  The behavior is undefined unless `blob` is
    /// non-null.
    void reset(const bdlbb::Blob*                 blob,
               const VariableSizeMessageIterator& other);

    /// Set the internal state of this instance to be same as default
    /// constructed, i.e., invalid.
    void clear();

    // ACCESSORS

    /// Return true if this iterator is initialized and valid, and `next()`
    /// can be called on this instance, or return false in all other cases.
    bool isValid() const;

    /// Return a const reference to the header of the message currently
    /// pointed to by this iterator.  The behavior is undefined unless
    /// `isValid` returns true.
    const HEADER& header() const;

    /// Return a const reference to the position of the header of the
    /// message currently pointed to by this iterator.  The behavior is
    /// undefined unless `isValid` returns true.
    const bmqu::BlobPosition& headerPosition() const;

    /// Dump the beginning of the blob associated to this iterator to the
    /// specified `stream`.
    void dumpBlob(bsl::ostream& stream) const;
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// ---------------------------------
// class VariableSizeMessageIterator
// ---------------------------------

// PRIVATE MANIPULATORS
template <class HEADER>
inline void VariableSizeMessageIterator<HEADER>::copyFrom(
    const VariableSizeMessageIterator& src)
{
    d_blobIter      = src.d_blobIter;
    d_advanceLength = src.d_advanceLength;

    if (!src.d_header.isSet()) {
        d_header.reset();
    }
    else {
        d_header.reset(src.d_header.blob(),
                       src.d_header.position(),
                       src.d_header.length());
    }
}

// PROTECTED ACCESSORS
template <class HEADER>
inline int VariableSizeMessageIterator<HEADER>::loadPayloadPosition(
    bmqu::BlobPosition* position) const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(position);
    BSLS_ASSERT_SAFE(isValid());

    return bmqu::BlobUtil::findOffsetSafe(
        position,
        *d_blobIter.blob(),
        d_blobIter.position(),
        (d_header->headerWords() * Protocol::k_WORD_SIZE));
}

// CREATORS
template <class HEADER>
inline VariableSizeMessageIterator<HEADER>::VariableSizeMessageIterator()
: d_blobIter(0, bmqu::BlobPosition(), 0, true)
, d_advanceLength(-1)
{
    // NOTHING
}

template <class HEADER>
inline VariableSizeMessageIterator<HEADER>::VariableSizeMessageIterator(
    const bdlbb::Blob* blob,
    const EventHeader& eventHeader)
: d_blobIter(0, bmqu::BlobPosition(), 0, true)  // no def ctor - set in reset
, d_advanceLength(-1)
{
    reset(blob, eventHeader);
}

template <class HEADER>
inline VariableSizeMessageIterator<HEADER>::VariableSizeMessageIterator(
    const VariableSizeMessageIterator& src)
: d_blobIter(0,
             bmqu::BlobPosition(),
             0,
             true)  // no def ctor - set in copyFrom
, d_advanceLength(-1)
{
    copyFrom(src);
}

// MANIPULATORS
template <class HEADER>
inline VariableSizeMessageIterator<HEADER>&
VariableSizeMessageIterator<HEADER>::operator=(
    const VariableSizeMessageIterator& rhs)
{
    if (this != &rhs) {
        copyFrom(rhs);
    }

    return *this;
}

template <class HEADER>
inline int VariableSizeMessageIterator<HEADER>::next()
{
    enum RcEnum {
        // Value for the various RC error categories
        /// There is another message after this one
        rc_HAS_NEXT = 1,
        /// This is the last message
        rc_AT_END = 0,
        /// The Iterator is in invalid state
        rc_INVALID = -1,
        /// HEADER is missing or incomplete
        rc_NO_HEADER = -2,
        /// The number of bytes in the blob is less than the header size OR
        /// payload size declared in the header
        rc_NOT_ENOUGH_BYTES = -3,
        /// The message declares a size smaller than its own header
        rc_INVALID_MESSAGE_SIZE = -4
    };

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!isValid())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        return rc_INVALID;  // RETURN
    }

    // Skip over the previous message, so that blobIter now points to the next
    // HEADER (if any)
    if (d_advanceLength != 0 && !d_blobIter.advance(d_advanceLength)) {
        return rc_AT_END;  // RETURN
    }

    // Read HEADER, supporting protocol evolution by reading as many bytes as
    // the header declares (and not as many as the size of the struct)
    d_header.reset(d_blobIter.blob(),
                   d_blobIter.position(),
                   -HEADER::k_MIN_HEADER_SIZE);

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!d_header.isSet())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        // We couldn't read a HEADER.. set the state of this iterator to
        // invalid
        d_advanceLength = -1;
        return rc_NO_HEADER;  // RETURN
    }

    const int headerSize = d_header->headerWords() * Protocol::k_WORD_SIZE;
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(headerSize <
                                              HEADER::k_MIN_HEADER_SIZE)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        d_advanceLength = -1;
        return rc_NO_HEADER;  // RETURN
    }

    d_header.resize(headerSize);
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!d_header.isSet())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        d_advanceLength = -1;
        return rc_NO_HEADER;  // RETURN
    }

    // A message at least as large as its header, itself at least
    // 'k_MIN_HEADER_SIZE', guarantees that the next call makes progress
    const int messageSize = d_header->messageWords() * Protocol::k_WORD_SIZE;
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(messageSize < headerSize)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        d_advanceLength = -1;
        return rc_INVALID_MESSAGE_SIZE;  // RETURN
    }

    // Validation: make sure blob has enough data as indicated by HEADER
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(d_blobIter.remaining() <
                                              messageSize)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        // Set the state of this iterator to invalid
        d_advanceLength = -1;
        return rc_NOT_ENOUGH_BYTES;  // RETURN
    }

    // Update 'advanceLength' for next message
    d_advanceLength = messageSize;

    return rc_HAS_NEXT;
}

template <class HEADER>
inline int
VariableSizeMessageIterator<HEADER>::reset(const bdlbb::Blob* blob,
                                           const EventHeader& eventHeader)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(blob);

    enum RcEnum {
        // Value for the various RC error categories
        /// Success
        rc_SUCCESS = 0,
        /// The blob contains only an event header (maybe not event complete);
        /// i.e., there are no messages in it
        rc_INVALID_EVENTHEADER = -1
    };

    d_blobIter.reset(blob, bmqu::BlobPosition(), blob->length(), true);

    const bool rc = d_blobIter.advance(eventHeader.headerWords() *
                                       Protocol::k_WORD_SIZE);
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!rc)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        // Set the state of this iterator to invalid
        d_advanceLength = -1;
        return rc_INVALID_EVENTHEADER;  // RETURN
    }

    // Below code snippet is needed so that 'next()' works seamlessly during
    // first invocation too, by reading the header from current position in
    // blob
    d_advanceLength = 0;

    return rc_SUCCESS;
}

template <class HEADER>
inline void VariableSizeMessageIterator<HEADER>::reset(
    const bdlbb::Blob*                 blob,
    const VariableSizeMessageIterator& other)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(blob);

    copyFrom(other);
    d_blobIter.reset(blob,
                     other.d_blobIter.position(),
                     other.d_blobIter.remaining(),
                     true);
}

template <class HEADER>
inline void VariableSizeMessageIterator<HEADER>::clear()
{
    d_blobIter.reset(0, bmqu::BlobPosition(), 0, true);
    d_header.reset();
    d_advanceLength = -1;
}

// ACCESSORS
template <class HEADER>
inline bool VariableSizeMessageIterator<HEADER>::isValid() const
{
    return (d_advanceLength != -1) && !d_blobIter.atEnd();
}

template <class HEADER>
inline const HEADER& VariableSizeMessageIterator<HEADER>::header() const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(isValid());

    return *d_header;
}

template <class HEADER>
inline const bmqu::BlobPosition&
VariableSizeMessageIterator<HEADER>::headerPosition() const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(isValid());

    return d_header.position();
}

template <class HEADER>
inline void
VariableSizeMessageIterator<HEADER>::dumpBlob(bsl::ostream& stream) const
{
    static const int k_MAX_BYTES_DUMP = 128;

    // For now, print only the beginning of the blob.. we may later on print
    // also the bytes around the current position
    if (d_blobIter.blob()) {
        stream << bmqu::BlobStartHexDumper(d_blobIter.blob(),
                                           k_MAX_BYTES_DUMP);
    }
    else {
        stream << "/no blob/";
    }
}

}  // close package namespace
}  // close enterprise namespace

#endif
