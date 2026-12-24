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

// bmqp_variablesizemessageiterator.t.cpp                             -*-C++-*-
#include <bmqp_variablesizemessageiterator.h>

// BMQ
#include <bmqp_protocol.h>
#include <bmqu_blob.h>
#include <bmqu_memoutstream.h>

// BDE
#include <bdlbb_blob.h>
#include <bdlbb_blobutil.h>
#include <bdlbb_pooledblobbufferfactory.h>
#include <bsl_algorithm.h>
#include <bsl_cstring.h>
#include <bsl_string.h>
#include <bsls_assert.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

/// Map a `HEADER` type to the type of the event it belongs to.
template <class HEADER>
struct EventTypeOf;

template <>
struct EventTypeOf<bmqp::StorageHeader> {
    static const bmqp::EventType::Enum value = bmqp::EventType::e_STORAGE;
};

template <>
struct EventTypeOf<bmqp::RecoveryHeader> {
    static const bmqp::EventType::Enum value = bmqp::EventType::e_RECOVERY;
};

/// Iterator exposing the protected `loadPayloadPosition` for testing.
template <class HEADER>
class TestIterator : public bmqp::VariableSizeMessageIterator<HEADER> {
  private:
    // PRIVATE TYPES
    typedef bmqp::VariableSizeMessageIterator<HEADER> Base;

  public:
    // CREATORS
    TestIterator()
    : Base()
    {
    }

    TestIterator(const bdlbb::Blob* blob, const bmqp::EventHeader& eventHeader)
    : Base(blob, eventHeader)
    {
    }

    // ACCESSORS
    using Base::loadPayloadPosition;
};

/// Maximum number of payload words of a message written by `populateBlob`.
const int k_MAX_PAYLOAD_WORDS = 2;

/// Return the number of payload words of the message at the specified
/// `index`, cycling through 0 to `k_MAX_PAYLOAD_WORDS` so that consecutive
/// messages differ in size, and a message may be made of its header only.
int payloadWordsOf(int index)
{
    return index % (k_MAX_PAYLOAD_WORDS + 1);
}

/// Return the byte that `populateBlob` fills the payload of the message at
/// the specified `index` with.
char patternOf(int index)
{
    return static_cast<char>(index + 1);
}

/// Return the number of words of the `HEADER` struct.
template <class HEADER>
int headerWords()
{
    return static_cast<int>(sizeof(HEADER) / bmqp::Protocol::k_WORD_SIZE);
}

/// Populate the specified `blob` with an event made of an `EventHeader` and
/// the specified `numMsgs` messages, each made of a `HEADER` and a payload of
/// `payloadWordsOf(i)` words whose every byte is `patternOf(i)`, and load
/// the corresponding event header into the specified `eh`.  Each `HEADER`
/// takes the specified `numHeaderWords` words: it is truncated if smaller
/// than the struct, and padded if larger.
template <class HEADER>
void populateBlob(bdlbb::Blob*       blob,
                  bmqp::EventHeader* eh,
                  int                numMsgs,
                  int                numHeaderWords = headerWords<HEADER>())
{
    int eventLength = static_cast<int>(sizeof(bmqp::EventHeader));
    for (int i = 0; i < numMsgs; ++i) {
        eventLength += (numHeaderWords + payloadWordsOf(i)) *
                       bmqp::Protocol::k_WORD_SIZE;
    }

    (*eh)
        .setLength(eventLength)
        .setType(EventTypeOf<HEADER>::value)
        .setHeaderWords(sizeof(bmqp::EventHeader) /
                        bmqp::Protocol::k_WORD_SIZE);
    bdlbb::BlobUtil::append(blob,
                            reinterpret_cast<const char*>(eh),
                            sizeof(bmqp::EventHeader));

    char      payload[k_MAX_PAYLOAD_WORDS * bmqp::Protocol::k_WORD_SIZE];
    const int headerSize = numHeaderWords * bmqp::Protocol::k_WORD_SIZE;
    const int structSize = static_cast<int>(sizeof(HEADER));
    const bsl::string padding(bsl::max(headerSize - structSize, 0),
                              '\xFF',
                              bmqtst::TestHelperUtil::allocator());
    for (int i = 0; i < numMsgs; ++i) {
        HEADER header;
        header.setHeaderWords(numHeaderWords);
        header.setMessageWords(numHeaderWords + payloadWordsOf(i));
        bdlbb::BlobUtil::append(blob,
                                reinterpret_cast<const char*>(&header),
                                bsl::min(headerSize, structSize));
        bdlbb::BlobUtil::append(blob,
                                padding.data(),
                                static_cast<int>(padding.length()));

        const int payloadSize = payloadWordsOf(i) *
                                bmqp::Protocol::k_WORD_SIZE;
        bsl::memset(payload, patternOf(i), payloadSize);
        bdlbb::BlobUtil::append(blob, payload, payloadSize);
    }
}

/// Return a pointer to the `HEADER` of the first message written by
/// `populateBlob` in the specified `blob`, which must hold the event in its
/// first buffer.
template <class HEADER>
HEADER* firstHeaderOf(bdlbb::Blob* blob)
{
    return reinterpret_cast<HEADER*>(blob->buffer(0).data() +
                                     sizeof(bmqp::EventHeader));
}

/// Return the offset in the specified `blob` of the specified `position`.
int offsetOf(const bdlbb::Blob& blob, const bmqu::BlobPosition& position)
{
    int       offset = -1;
    const int rc     = bmqu::BlobUtil::positionToOffsetSafe(&offset,
                                                        blob,
                                                        position);
    BSLS_ASSERT_OPT(rc == 0);
    return offset;
}

/// Return `true` if the specified `iter`, pointing into the specified
/// `blob`, is on the message at the specified `index` starting at the
/// specified `offset`, with a header of the specified `numHeaderWords`: same
/// header, header position, payload position and payload bytes.  Return
/// `false` otherwise.
template <class HEADER>
bool isAtMessage(const TestIterator<HEADER>& iter,
                 const bdlbb::Blob&          blob,
                 int                         index,
                 int                         offset,
                 int                         numHeaderWords)
{
    BSLS_ASSERT_OPT(iter.isValid());

    const int headerSize  = numHeaderWords * bmqp::Protocol::k_WORD_SIZE;
    const int payloadSize = payloadWordsOf(index) *
                            bmqp::Protocol::k_WORD_SIZE;

    if (iter.header().headerWords() != numHeaderWords ||
        iter.header().messageWords() !=
            numHeaderWords + payloadWordsOf(index) ||
        offsetOf(blob, iter.headerPosition()) != offset) {
        return false;  // RETURN
    }

    bmqu::BlobPosition payloadPosition;
    if (iter.loadPayloadPosition(&payloadPosition) != 0 ||
        offsetOf(blob, payloadPosition) != offset + headerSize) {
        return false;  // RETURN
    }

    char payload[k_MAX_PAYLOAD_WORDS * bmqp::Protocol::k_WORD_SIZE];
    if (payloadSize > 0 && bmqu::BlobUtil::readNBytes(payload,
                                                      blob,
                                                      payloadPosition,
                                                      payloadSize) != 0) {
        return false;  // RETURN
    }
    for (int i = 0; i < payloadSize; ++i) {
        if (payload[i] != patternOf(index)) {
            return false;  // RETURN
        }
    }
    return true;
}

/// Return the offset in the event of the message at the specified `index`
/// written by `populateBlob` with the specified `numHeaderWords`.
int messageOffsetOf(int index, int numHeaderWords)
{
    int offset = static_cast<int>(sizeof(bmqp::EventHeader));
    for (int i = 0; i < index; ++i) {
        offset += (numHeaderWords + payloadWordsOf(i)) *
                  bmqp::Protocol::k_WORD_SIZE;
    }
    return offset;
}

/// Check iteration, copy, `reset` and `clear` for
/// `VariableSizeMessageIterator<HEADER>` over an event of the specified
/// `numMsgs` messages with headers of the specified `numHeaderWords`, stored
/// in blob buffers of the specified `bufferSize`.
template <class HEADER>
void verifyIteration(int numMsgs, int numHeaderWords, int bufferSize)
{
    typedef TestIterator<HEADER> Iterator;

    bdlbb::PooledBlobBufferFactory bufferFactory(
        bufferSize,
        bmqtst::TestHelperUtil::allocator());
    bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    bmqp::EventHeader eventHeader;
    populateBlob<HEADER>(&blob, &eventHeader, numMsgs, numHeaderWords);

    Iterator iter(&blob, eventHeader);
    BMQTST_ASSERT(iter.isValid());

    // Copy before iterating; the copy must iterate independently
    Iterator copy(iter);
    BMQTST_ASSERT(copy.isValid());

    int count = 0;
    int rc    = 0;
    while ((rc = iter.next()) == 1) {
        BSLS_ASSERT_OPT(iter.isValid());
        BMQTST_ASSERT_D(count,
                        isAtMessage(iter,
                                    blob,
                                    count,
                                    messageOffsetOf(count, numHeaderWords),
                                    numHeaderWords));

        // Assignment in the middle of the iteration keeps the position
        Iterator assigned;
        assigned = iter;
        BSLS_ASSERT_OPT(assigned.isValid());
        BMQTST_ASSERT_D(count,
                        isAtMessage(assigned,
                                    blob,
                                    count,
                                    messageOffsetOf(count, numHeaderWords),
                                    numHeaderWords));

        ++count;
    }
    BMQTST_ASSERT_EQ(rc, 0);
    BMQTST_ASSERT_EQ(count, numMsgs);
    BMQTST_ASSERT(!iter.isValid());
    BMQTST_ASSERT_LT(iter.next(), 0);  // rc_INVALID

    int copyCount = 0;
    while (copy.next() == 1) {
        BMQTST_ASSERT_D(copyCount,
                        isAtMessage(copy,
                                    blob,
                                    copyCount,
                                    messageOffsetOf(copyCount, numHeaderWords),
                                    numHeaderWords));
        ++copyCount;
    }
    BMQTST_ASSERT_EQ(copyCount, numMsgs);

    // 'reset(blob, other)' continues from the position of 'other' on another
    // blob holding the same data
    {
        Iterator first(&blob, eventHeader);
        BMQTST_ASSERT_EQ(first.next(), 1);

        bdlbb::Blob copiedBlob(blob, bmqtst::TestHelperUtil::allocator());
        Iterator    moved;
        moved.reset(&copiedBlob, first);
        BMQTST_ASSERT(moved.isValid());
        BMQTST_ASSERT(isAtMessage(moved,
                                  copiedBlob,
                                  0,
                                  messageOffsetOf(0, numHeaderWords),
                                  numHeaderWords));

        int index = 1;
        while (moved.next() == 1) {
            BMQTST_ASSERT_D(index,
                            isAtMessage(moved,
                                        copiedBlob,
                                        index,
                                        messageOffsetOf(index, numHeaderWords),
                                        numHeaderWords));
            ++index;
        }
        BMQTST_ASSERT_EQ(index, numMsgs);
    }

    // 'clear' makes the iterator invalid, and 'reset' makes it usable again
    iter.clear();
    BMQTST_ASSERT(!iter.isValid());
    BMQTST_ASSERT_LT(iter.next(), 0);  // rc_INVALID
    BMQTST_ASSERT_EQ(iter.reset(&blob, eventHeader), 0);
    BMQTST_ASSERT(iter.isValid());
    BMQTST_ASSERT_EQ(iter.next(), 1);
    BMQTST_ASSERT(isAtMessage(iter,
                              blob,
                              0,
                              messageOffsetOf(0, numHeaderWords),
                              numHeaderWords));
}

/// Check that `next` on an iterator over the specified `blob` and
/// `eventHeader` fails and leaves the iterator invalid, after returning the
/// specified `numValid` valid messages.
template <class HEADER>
void verifyNextFails(const bdlbb::Blob&       blob,
                     const bmqp::EventHeader& eventHeader,
                     int                      numValid)
{
    TestIterator<HEADER> iter;
    BMQTST_ASSERT_EQ(iter.reset(&blob, eventHeader), 0);
    for (int i = 0; i < numValid; ++i) {
        BMQTST_ASSERT_EQ_D(i, iter.next(), 1);
    }
    BMQTST_ASSERT_LT(iter.next(), 0);
    BMQTST_ASSERT(!iter.isValid());
    BMQTST_ASSERT_LT(iter.next(), 0);  // rc_INVALID
}

/// Check that `reset` and `next` reject malformed events for
/// `VariableSizeMessageIterator<HEADER>`.
template <class HEADER>
void verifyMalformed()
{
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());

    // Blob holding only the EventHeader: rejected in 'reset'
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 1);
        blob.setLength(sizeof(bmqp::EventHeader));

        TestIterator<HEADER> iter;
        BMQTST_ASSERT_LT(iter.reset(&blob, eventHeader),
                         0);  // rc_INVALID_EVENTHEADER
        BMQTST_ASSERT(!iter.isValid());
        BMQTST_ASSERT_LT(iter.next(), 0);  // rc_INVALID
    }

    // Fewer bytes than 'k_MIN_HEADER_SIZE' after the EventHeader
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 1);
        blob.setLength(static_cast<int>(sizeof(bmqp::EventHeader)) +
                       HEADER::k_MIN_HEADER_SIZE - 1);

        verifyNextFails<HEADER>(blob, eventHeader, 0);  // rc_NO_HEADER
    }

    // Header declaring fewer words than 'k_MIN_HEADER_SIZE'
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 2);
        firstHeaderOf<HEADER>(&blob)->setHeaderWords(0);

        verifyNextFails<HEADER>(blob, eventHeader, 0);  // rc_NO_HEADER
    }

    // Header declaring more bytes than the blob holds
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 1);
        blob.setLength(
            static_cast<int>(sizeof(bmqp::EventHeader) + sizeof(HEADER)) - 1);

        verifyNextFails<HEADER>(blob, eventHeader, 0);  // rc_NO_HEADER
    }

    // Zero message words: the message would not advance the iterator
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 2);
        firstHeaderOf<HEADER>(&blob)->setMessageWords(0);

        verifyNextFails<HEADER>(blob,
                                eventHeader,
                                0);  // rc_INVALID_MESSAGE_SIZE
    }

    // Message words smaller than the header words
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 2);
        firstHeaderOf<HEADER>(&blob)->setMessageWords(headerWords<HEADER>() -
                                                      1);

        verifyNextFails<HEADER>(blob,
                                eventHeader,
                                0);  // rc_INVALID_MESSAGE_SIZE
    }

    // Message declaring more bytes than the blob holds
    {
        bdlbb::Blob blob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
        bmqp::EventHeader eventHeader;
        populateBlob<HEADER>(&blob, &eventHeader, 2);  // payloads: 0, 1 word
        blob.setLength(blob.length() - 1);

        verifyNextFails<HEADER>(blob, eventHeader, 1);  // rc_NOT_ENOUGH_BYTES
    }
}

}  // close unnamed namespace

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
{
    // --------------------------------------------------------------------
    // BREATHING TEST
    //
    // Concerns:
    //   A default-constructed iterator is invalid, and dumps '/no blob/'.
    //
    // Testing:
    //   VariableSizeMessageIterator();
    //   bool isValid() const;
    //   void dumpBlob(bsl::ostream& stream) const;
    // --------------------------------------------------------------------
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bmqp::VariableSizeMessageIterator<bmqp::StorageHeader> iter;
    BMQTST_ASSERT(!iter.isValid());
    BMQTST_ASSERT_LT(iter.next(), 0);  // rc_INVALID

    bmqu::MemOutStream stream(bmqtst::TestHelperUtil::allocator());
    iter.dumpBlob(stream);
    BMQTST_ASSERT_EQ(stream.str(), "/no blob/");
}

static void test2_iteration()
{
    // --------------------------------------------------------------------
    // ITERATION
    //
    // Concerns:
    //   For each instantiation used by the package (Storage, Recovery),
    //   whether or not headers are split across blob buffers, and whether
    //   the headers are smaller than, as large as, or larger than the
    //   'HEADER' struct:
    //     1. 'next' visits exactly the messages of the event, in order, with
    //        the right header, header position and payload, then returns 0
    //        and leaves the iterator invalid.
    //     2. Copy construction and assignment produce independent
    //        iterators positioned on the same message.
    //     3. 'reset(blob, other)' resumes from the position of 'other'.
    //     4. 'clear' invalidates the iterator, and 'reset' revalidates it.
    //
    // Testing:
    //   VariableSizeMessageIterator(const bdlbb::Blob*, const EventHeader&);
    //   VariableSizeMessageIterator(const VariableSizeMessageIterator&);
    //   operator=(const VariableSizeMessageIterator&);
    //   int next();
    //   int reset(const bdlbb::Blob*, const EventHeader&);
    //   void reset(const bdlbb::Blob*, const VariableSizeMessageIterator&);
    //   void clear();
    //   const HEADER& header() const;
    //   const bmqu::BlobPosition& headerPosition() const;
    //   int loadPayloadPosition(bmqu::BlobPosition*) const;
    // --------------------------------------------------------------------
    bmqtst::TestHelper::printTestName("ITERATION");

    const int k_NUM_MSGS[]     = {1, 7};
    const int k_BUFFER_SIZES[] = {1024, 7};
    // Smaller than, as large as, and larger than the 'HEADER' struct
    const int k_HEADER_WORDS_DELTAS[] = {-1, 0, 1};
    for (size_t i = 0; i < sizeof(k_NUM_MSGS) / sizeof(*k_NUM_MSGS); ++i) {
        for (size_t j = 0;
             j < sizeof(k_BUFFER_SIZES) / sizeof(*k_BUFFER_SIZES);
             ++j) {
            for (size_t k = 0; k < sizeof(k_HEADER_WORDS_DELTAS) /
                                       sizeof(*k_HEADER_WORDS_DELTAS);
                 ++k) {
                const int delta = k_HEADER_WORDS_DELTAS[k];
                verifyIteration<bmqp::StorageHeader>(
                    k_NUM_MSGS[i],
                    headerWords<bmqp::StorageHeader>() + delta,
                    k_BUFFER_SIZES[j]);
                verifyIteration<bmqp::RecoveryHeader>(
                    k_NUM_MSGS[i],
                    headerWords<bmqp::RecoveryHeader>() + delta,
                    k_BUFFER_SIZES[j]);
            }
        }
    }
}

static void test3_malformed()
{
    // --------------------------------------------------------------------
    // MALFORMED EVENT
    //
    // Concerns:
    //   For each instantiation used by the package, 'reset' fails if the
    //   blob holds only the 'EventHeader', and 'next' fails and leaves the
    //   iterator invalid if the message:
    //     1. has fewer bytes than 'k_MIN_HEADER_SIZE',
    //     2. declares fewer header words than 'k_MIN_HEADER_SIZE',
    //     3. declares a header larger than the bytes left in the blob,
    //     4. declares zero message words, which would not advance the
    //        iterator,
    //     5. declares fewer message words than header words,
    //     6. declares more bytes than the blob holds, after the valid
    //        messages preceding it have been returned.
    //
    // Testing:
    //   int reset(const bdlbb::Blob*, const EventHeader&);
    //   int next();
    // --------------------------------------------------------------------
    bmqtst::TestHelper::printTestName("MALFORMED EVENT");

    verifyMalformed<bmqp::StorageHeader>();
    verifyMalformed<bmqp::RecoveryHeader>();
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    switch (guard.testCase()) {
    case 0:
    case 3: test3_malformed(); break;
    case 2: test2_iteration(); break;
    case 1: test1_breathingTest(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
