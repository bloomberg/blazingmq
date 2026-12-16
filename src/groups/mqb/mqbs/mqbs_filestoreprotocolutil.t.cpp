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

#include <mqbs_filestoreprotocolutil.h>

// MQB
#include <mqbs_mappedfiledescriptor.h>
#include <mqbs_memoryblock.h>
#include <mqbs_offsetptr.h>

// BMQ
#include <bmqp_protocolutil.h>

// BDE
#include <bdlbb_pooledblobbufferfactory.h>
#include <bdlf_bind.h>
#include <bsl_string.h>
#include <bsl_unordered_map.h>
#include <bslma_default.h>
#include <bslmt_barrier.h>
#include <bslmt_threadgroup.h>
#include <bsls_platform.h>
#include <bsls_timeutil.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// BDE
#include <bsl_algorithm.h>
#include <bsl_cstddef.h>
#include <bsl_cstring.h>
#include <bsl_limits.h>

// SYSTEM
#include <sys/mman.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

// CONSTANTS
const bsl::size_t MD5_DIGEST_BYTES = 16;

// ALIASES
typedef bsl::unordered_map<bsl::string, bsl::string> Results;
typedef Results::const_iterator                      ResultsIt;

// FUNCTIONS

static void bytesFromHex(bsl::string* destination, const bsl::string& source)
// ------------------------------------------------------------------------
// Transforms Hex numbers from the specified 'source' string to bytes and
// stores them in the specified 'destination' string.  Each pair of
// characters from 'source' will be interpreted like hexadecimal number and
// stored into 'destination' as a single char.  If length of 'source' is an
// odd number, the last character will be ignored.
// ------------------------------------------------------------------------
{
    destination->clear();
    destination->reserve(source.size() / 2);
    bsl::string::const_iterator src = source.begin();
    while (src != source.end() && (src + 1) != source.end()) {
        bslstl::StringRef sub(src, src + 2);
        destination->push_back(static_cast<char>(bsl::stoi(sub, 0, 16)));
        src += 2;
    }
}

static void jobForThreadPool(const Results* testData, bslmt::Barrier* barrier)
// ------------------------------------------------------------------------
// Calculates MD5 hashes from keys of the specified 'testData' object and
// compares them with corresponding values.  The specified 'barrier' is
// used to start all the jobs simultaneously in the different threads.
// ------------------------------------------------------------------------
{
    bdlbb::PooledBlobBufferFactory factory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqu::BlobPosition startPos;

    barrier->wait();
    for (int i = 0; i < 1000; ++i) {
        for (ResultsIt r = testData->begin(); r != testData->end(); ++r) {
            const bsl::string& source = r->first;
            const bsl::string& hex    = r->second;
            bsl::string        expected(bmqtst::TestHelperUtil::allocator());
            bytesFromHex(&expected, hex);

            bdlbb::Blob localBlob(&factory,
                                  bmqtst::TestHelperUtil::allocator());
            localBlob.setLength(source.size());
            bsl::memcpy(localBlob.buffer(0).data(),
                        source.c_str(),
                        source.size());
            bdlde::Md5::Md5Digest buffer;

            int rc = -1;
            BMQTST_ASSERT_PASS(
                rc = mqbs::FileStoreProtocolUtil::calculateMd5Digest(
                    &buffer,
                    localBlob,
                    startPos,
                    source.size()));
            BMQTST_ASSERT_EQ(0, rc);
            bsl::string result(buffer.buffer(),
                               MD5_DIGEST_BYTES,
                               bmqtst::TestHelperUtil::allocator());
            BMQTST_ASSERT_EQ(result, expected);
        }
    }
}

/// Assert that `loadAppInfos` rejects the specified `numAppIds` entries in
/// the specified `block` without loading any pair, reporting the specified
/// `description` on failure.
static void assertAppInfosRejected(const mqbs::MemoryBlock& block,
                                   unsigned int             numAppIds,
                                   const char*              description)
{
    mqbi::Storage::AppInfos appIdKeyPairs(bmqtst::TestHelperUtil::allocator());

    const int rc = mqbs::FileStoreProtocolUtil::loadAppInfos(&appIdKeyPairs,
                                                             block,
                                                             numAppIds);

    BMQTST_ASSERT_NE_D(description, 0, rc);
    BMQTST_ASSERT_EQ_D(description, 0u, appIdKeyPairs.size());
}

}  // close unnamed namespace

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_hasBmqHeader()
// ------------------------------------------------------------------------
// Testing:
//   static int hasBmqHeader(const MemoryBlock& block);
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("HAS BlazingMQ HEADER");

    using namespace mqbs;

    {
        // Empty block
        MemoryBlock          block;
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        BMQTST_ASSERT_EQ(FileStoreProtocolUtil::hasBmqHeader(mfd), -1);
    }

    {
        // Sufficient minimum bytes for header but magic mismatch
        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(
                FileHeader::k_MIN_HEADER_SIZE + 3));
        bsl::memset(p, 0, FileHeader::k_MIN_HEADER_SIZE + 3);
        MemoryBlock          block(p, FileHeader::k_MIN_HEADER_SIZE + 3);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(FileHeader::k_MIN_HEADER_SIZE + 3);
        BMQTST_ASSERT_EQ(-2, FileStoreProtocolUtil::hasBmqHeader(mfd));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Sufficient bytes as per sizeof(FileHeader) but not
        // header.headerWords()

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(sizeof(FileHeader)));
        MemoryBlock          block(p, sizeof(FileHeader));
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(sizeof(FileHeader));

        OffsetPtr<FileHeader> fh(block, 0);
        new (fh.get()) FileHeader();

        // Update 'headerWords' field with a value > block.size()
        fh->setHeaderWords(block.size() / 4 + 10);

        BMQTST_ASSERT_EQ(-4, FileStoreProtocolUtil::hasBmqHeader(mfd));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // All good
        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(sizeof(FileHeader) +
                                                          100));
        MemoryBlock          block(p, sizeof(FileHeader) + 100);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(sizeof(FileHeader) + 100);

        OffsetPtr<FileHeader> fh(block, 0);
        new (fh.get()) FileHeader();
        fh->setFileType(FileType::e_JOURNAL);
        BMQTST_ASSERT_EQ(0, FileStoreProtocolUtil::hasBmqHeader(mfd));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }
}

static void test2_lastJournalRecord()
// ------------------------------------------------------------------------
// Testing:
//   lastJournalRecord()
// ------------------------------------------------------------------------
{
    using namespace mqbs;

    {
        // Journal contains FileHeader, JournalHeader and 10 records.  Last
        // record is corrupt.

        const unsigned int  numRecords = 10;
        bsls::Types::Uint64 blockSize =
            sizeof(FileHeader) + sizeof(JournalFileHeader) +
            (numRecords * FileStoreProtocol::k_JOURNAL_RECORD_SIZE);

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);

        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        for (unsigned int i = 0; i < numRecords; ++i) {
            OffsetPtr<DeletionRecord> rec(block, currPos);
            new (rec.get()) DeletionRecord();

            if (i == (numRecords - 1)) {
                // Corrupt last record
                rec->setMagic(123);
            }
            else {
                rec->setMagic(RecordHeader::k_MAGIC);
            }
            currPos += FileStoreProtocol::k_JOURNAL_RECORD_SIZE;
        }

        bsls::Types::Uint64 lastRecordPos =
            currPos - (2 * FileStoreProtocol::k_JOURNAL_RECORD_SIZE);

        BMQTST_ASSERT_EQ(lastRecordPos,
                         FileStoreProtocolUtil::lastJournalRecord(
                             mfd,
                             *fh,
                             *jfh,
                             0));  // last journal sync point

        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Last journal sync point *is* the last valid record
        bsls::Types::Uint64 lastJournalSyncPoint = 1000;

        bsls::Types::Uint64 blockSize =
            lastJournalSyncPoint +
            (2 * FileStoreProtocol::k_JOURNAL_RECORD_SIZE) - 1;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);
        FileHeader        fh;
        JournalFileHeader jfh;

        BMQTST_ASSERT_EQ(
            lastJournalSyncPoint,
            FileStoreProtocolUtil::lastJournalRecord(mfd,
                                                     fh,
                                                     jfh,
                                                     lastJournalSyncPoint));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // 50 records present after last journal sync point
        bsls::Types::Uint64 lastJournalSyncPoint = 1000;
        unsigned int        numRecords           = 50;

        bsls::Types::Uint64 blockSize =
            lastJournalSyncPoint +
            (numRecords + 1) * FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        bsls::Types::Uint64 currPos = lastJournalSyncPoint +
                                      FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        bsls::Types::Uint64 lastValidRecordPos =
            blockSize - FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);
        FileHeader        fh;
        JournalFileHeader jfh;

        // Make all 50 records after 'lastJournalSyncPoint' valid
        for (unsigned int i = 0; i < numRecords; ++i) {
            OffsetPtr<MessageRecord> msgRec(block, currPos);
            new (msgRec.get()) MessageRecord();
            msgRec->setMagic(RecordHeader::k_MAGIC);
            currPos += FileStoreProtocol::k_JOURNAL_RECORD_SIZE;
        }

        bsls::Types::Uint64 result = FileStoreProtocolUtil::lastJournalRecord(
            mfd,
            fh,
            jfh,
            lastJournalSyncPoint);

        BMQTST_ASSERT_EQ(lastValidRecordPos, result);

        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Journal contains FileHeader and JournalFileHeader (i.e., no
        // record or syncpt).

        bsls::Types::Uint64 blockSize = sizeof(FileHeader) +
                                        sizeof(JournalFileHeader);

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);

        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        bsls::Types::Uint64 result =
            FileStoreProtocolUtil::lastJournalRecord(mfd, *fh, *jfh, 0);
        BMQTST_ASSERT_EQ(0ULL, result);

        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }
}

static void test3_lastJournalSyncPoint()
// ------------------------------------------------------------------------
// Testing:
//   lastJournalSyncPoint()
// ------------------------------------------------------------------------
{
    using namespace mqbs;

    {
        // Journal contains FileHeader, JournalHeader and 10 records, but
        // contains no sync points (indicated by journal header)

        const unsigned int  numRecords = 10;
        bsls::Types::Uint64 blockSize =
            sizeof(FileHeader) + sizeof(JournalFileHeader) +
            numRecords * FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);
        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        for (unsigned int i = 0; i < numRecords; ++i) {
            OffsetPtr<DeletionRecord> rec(block, currPos);
            new (rec.get()) DeletionRecord();
            rec->setMagic(RecordHeader::k_MAGIC);
            currPos += FileStoreProtocol::k_JOURNAL_RECORD_SIZE;
        }

        BMQTST_ASSERT_EQ(
            0ULL,
            FileStoreProtocolUtil::lastJournalSyncPoint(mfd, *fh, *jfh));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Journal contains FileHeader, JournalHeader and zero records.

        const unsigned int  numRecords = 0;
        bsls::Types::Uint64 blockSize =
            sizeof(FileHeader) + sizeof(JournalFileHeader) +
            numRecords * FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);

        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        BMQTST_ASSERT_EQ(
            0ULL,
            FileStoreProtocolUtil::lastJournalSyncPoint(mfd, *fh, *jfh));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Journal contains FileHeader, JournalHeader and 10 records.  7th
        // record is sync point.

        const unsigned int  numRecords = 10;
        bsls::Types::Uint64 blockSize =
            sizeof(FileHeader) + sizeof(JournalFileHeader) +
            numRecords * FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);

        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        bsls::Types::Uint64 syncPointPos = 0;

        for (unsigned int i = 0; i < numRecords; ++i) {
            if (6 == i) {
                // 7th record is sync point
                syncPointPos = currPos;
                OffsetPtr<JournalOpRecord> rec(block, currPos);
                new (rec.get()) JournalOpRecord(JournalOpType::e_SYNCPOINT,
                                                SyncPointType::e_REGULAR,
                                                10000,  // seqNum
                                                10,     // primaryNodeId
                                                2,      // primaryLeaseId
                                                80,     // dataFilePos
                                                10,     // qlistFilePos
                                                RecordHeader::k_MAGIC);
                rec->header()
                    .setPrimaryLeaseId(i * 10 + 1)
                    .setSequenceNumber(i * 10 + 10);
            }
            else {
                OffsetPtr<DeletionRecord> rec(block, currPos);
                new (rec.get()) DeletionRecord();
                rec->header()
                    .setPrimaryLeaseId(i * 10 + 1)
                    .setSequenceNumber(i * 10 + 10);
                rec->setMagic(RecordHeader::k_MAGIC);
            }
            currPos += FileStoreProtocol::k_JOURNAL_RECORD_SIZE;
        }

        BMQTST_ASSERT_EQ(
            syncPointPos,
            FileStoreProtocolUtil::lastJournalSyncPoint(mfd, *fh, *jfh));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Journal contains FileHeader, JournalHeader and 1 record.  The
        // only record present is *not* sync point

        const unsigned int  numRecords = 1;
        bsls::Types::Uint64 blockSize =
            sizeof(FileHeader) + sizeof(JournalFileHeader) +
            numRecords * FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);

        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        for (unsigned int i = 0; i < numRecords; ++i) {
            // Can be any record except sync point
            OffsetPtr<DeletionRecord> rec(block, currPos);
            new (rec.get()) DeletionRecord();
            rec->setMagic(RecordHeader::k_MAGIC);
            currPos += FileStoreProtocol::k_JOURNAL_RECORD_SIZE;
        }

        BMQTST_ASSERT_EQ(
            0ULL,
            FileStoreProtocolUtil::lastJournalSyncPoint(mfd, *fh, *jfh));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }

    {
        // Journal contains FileHeader, JournalHeader and 1 record.  The
        // only record present *is* sync point

        const unsigned int  numRecords = 1;
        bsls::Types::Uint64 blockSize =
            sizeof(FileHeader) + sizeof(JournalFileHeader) +
            numRecords * FileStoreProtocol::k_JOURNAL_RECORD_SIZE;

        char* p = static_cast<char*>(
            bmqtst::TestHelperUtil::allocator()->allocate(blockSize));

        MemoryBlock          block(p, blockSize);
        MappedFileDescriptor mfd;
        mfd.setBlock(block);
        mfd.setFileSize(blockSize);

        bsls::Types::Uint64   currPos = 0;
        OffsetPtr<FileHeader> fh(block, currPos);
        new (fh.get()) FileHeader();
        currPos += sizeof(FileHeader);

        OffsetPtr<JournalFileHeader> jfh(block, currPos);
        new (jfh.get()) JournalFileHeader();
        currPos += sizeof(JournalFileHeader);

        bsls::Types::Uint64 syncPointPos = 0;
        for (unsigned int i = 0; i < numRecords; ++i) {
            // Must be sync point record
            OffsetPtr<JournalOpRecord> rec(block, currPos);
            new (rec.get()) JournalOpRecord(JournalOpType::e_SYNCPOINT,
                                            SyncPointType::e_REGULAR,
                                            10000,  // seqNum
                                            10,     // leaderTerm
                                            2,      // leaderNodeId
                                            80,     // DataFilePos
                                            20,     // QlistFilePos
                                            RecordHeader::k_MAGIC);
            rec->header()
                .setPrimaryLeaseId(i * 10 + 1)
                .setSequenceNumber(i * 10 + 10);
            syncPointPos = currPos;
            currPos += FileStoreProtocol::k_JOURNAL_RECORD_SIZE;
        }

        BMQTST_ASSERT_EQ(
            syncPointPos,
            FileStoreProtocolUtil::lastJournalSyncPoint(mfd, *fh, *jfh));
        bmqtst::TestHelperUtil::allocator()->deallocate(p);
    }
}

static void test4_loadQueueRecordLayout()
// ------------------------------------------------------------------------
// Testing:
//   loadQueueRecordLayout()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("LOAD QUEUE RECORD LAYOUT");

    // A 42 character URI padded to 44 bytes, i.e. 11 WORDs.
    const unsigned int k_URI_LEN   = 44u;
    const unsigned int k_URI_WORDS = k_URI_LEN / bmqp::Protocol::k_WORD_SIZE;
    const unsigned int k_HEADER_WORDS = sizeof(mqbs::QueueRecordHeader) /
                                        bmqp::Protocol::k_WORD_SIZE;
    // 'QueueRecordHeader' + padded URI + URI hash + magic word.
    const unsigned int k_RECORD_WORDS = k_HEADER_WORDS + k_URI_WORDS + 4 + 1;

    unsigned int headerLen     = 0;
    unsigned int paddedUriLen  = 0;
    unsigned int appIdsAreaLen = 0;

    {
        // A record with no appIds.

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(k_URI_WORDS)
            .setHeaderWords(k_HEADER_WORDS)
            .setQueueRecordWords(k_RECORD_WORDS);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
        BMQTST_ASSERT_EQ(sizeof(mqbs::QueueRecordHeader), headerLen);
        BMQTST_ASSERT_EQ(k_URI_LEN, paddedUriLen);
        BMQTST_ASSERT_EQ(0u, appIdsAreaLen);
    }

    {
        // The same record declaring one appId: the layout is still
        // consistent, and it is up to 'loadAppInfos' to reject the empty
        // application-ID area.

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(k_URI_WORDS)
            .setNumAppIds(1)
            .setHeaderWords(k_HEADER_WORDS)
            .setQueueRecordWords(k_RECORD_WORDS);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
        BMQTST_ASSERT_EQ(0u, appIdsAreaLen);
    }

    {
        // A record with room for one 'AppIdHeader', a one WORD appId and its
        // appKey.
        const unsigned int k_APP_IDS_AREA_WORDS =
            1 + 1 + 4;  // header + appId + appKey
        const unsigned int k_APP_IDS_AREA_LEN = k_APP_IDS_AREA_WORDS *
                                                bmqp::Protocol::k_WORD_SIZE;

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(k_URI_WORDS)
            .setNumAppIds(1)
            .setHeaderWords(k_HEADER_WORDS)
            .setQueueRecordWords(k_RECORD_WORDS + k_APP_IDS_AREA_WORDS);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
        BMQTST_ASSERT_EQ(k_APP_IDS_AREA_LEN, appIdsAreaLen);
    }

    {
        // 'headerWords' below 'QueueRecordHeader::k_MIN_HEADER_SIZE'.

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(k_URI_WORDS)
            .setHeaderWords(mqbs::QueueRecordHeader::k_MIN_HEADER_SIZE - 1)
            .setQueueRecordWords(k_RECORD_WORDS);

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
    }

    {
        // Zero 'queueUriLengthWords'.

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(0)
            .setHeaderWords(k_HEADER_WORDS)
            .setQueueRecordWords(k_RECORD_WORDS);

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
    }

    {
        // 'queueRecordWords' one WORD short of the sections the header
        // declares: the application-ID area size would underflow.

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(k_URI_WORDS)
            .setHeaderWords(k_HEADER_WORDS)
            .setQueueRecordWords(k_RECORD_WORDS - 1);

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
    }

    {
        // The largest values the header fields can hold.

        mqbs::QueueRecordHeader header;
        header.setQueueUriLengthWords(0xFFFF)
            .setHeaderWords(0xFF)
            .setQueueRecordWords(0xFFFFFF);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadQueueRecordLayout(&headerLen,
                                                               &paddedUriLen,
                                                               &appIdsAreaLen,
                                                               header));
        BMQTST_ASSERT_EQ(0xFF * 4u, headerLen);
        BMQTST_ASSERT_EQ(0xFFFF * 4u, paddedUriLen);
        BMQTST_ASSERT_EQ(0xFFFFFF * 4u - 0xFF * 4u - 0xFFFF * 4u - 16u - 4u,
                         appIdsAreaLen);
    }
}

static void test5_loadUnpaddedLength()
// ------------------------------------------------------------------------
// Testing:
//   loadUnpaddedLength()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("LOAD UNPADDED LENGTH");

    char         buffer[8] = {0};
    unsigned int length    = 0;

    for (int padding = 1; padding <= 4; ++padding) {
        buffer[7] = static_cast<char>(padding);

        BMQTST_ASSERT_EQ_D(
            padding,
            0,
            mqbs::FileStoreProtocolUtil::loadUnpaddedLength(&length,
                                                            buffer,
                                                            sizeof(buffer)));
        BMQTST_ASSERT_EQ_D(padding, 8u - padding, length);
    }

    {
        // A padding byte of zero.

        buffer[7] = 0;

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadUnpaddedLength(&length,
                                                            buffer,
                                                            sizeof(buffer)));
    }

    {
        // A padding byte larger than a WORD.

        buffer[7] = bmqp::Protocol::k_WORD_SIZE + 1;

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadUnpaddedLength(&length,
                                                            buffer,
                                                            sizeof(buffer)));
    }

    {
        // A padding byte which, read as a 'char', would yield a length
        // greater than the padded one.

        buffer[7] = static_cast<char>(0x80);

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadUnpaddedLength(&length,
                                                            buffer,
                                                            sizeof(buffer)));
    }

    {
        // A padding byte larger than the field it pads.

        buffer[1] = 4;

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadUnpaddedLength(&length,
                                                            buffer,
                                                            2));
    }
}

static void test6_hasValidQueueRecordMagic()
// ------------------------------------------------------------------------
// Testing:
//   hasValidQueueRecordMagic()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("HAS VALID QUEUE RECORD MAGIC");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    const unsigned int k_RECORD_OFFSET = 8;
    const unsigned int k_RECORD_LEN    = 16;
    const unsigned int k_BLOCK_LEN     = k_RECORD_OFFSET + k_RECORD_LEN;

    char* p = static_cast<char*>(alloc->allocate(k_BLOCK_LEN));
    bsl::memset(p, 0, k_BLOCK_LEN);

    mqbs::MemoryBlock                      block(p, k_BLOCK_LEN);
    mqbs::OffsetPtr<bdlb::BigEndianUint32> magic(block, k_BLOCK_LEN - 4);

    *magic = mqbs::QueueRecordHeader::k_MAGIC;
    BMQTST_ASSERT(
        mqbs::FileStoreProtocolUtil::hasValidQueueRecordMagic(block,
                                                              k_RECORD_OFFSET,
                                                              k_RECORD_LEN));

    *magic = mqbs::QueueRecordHeader::k_MAGIC + 1;
    BMQTST_ASSERT(
        !mqbs::FileStoreProtocolUtil::hasValidQueueRecordMagic(block,
                                                               k_RECORD_OFFSET,
                                                               k_RECORD_LEN));

    alloc->deallocate(p);
}

static void test7_loadAppInfos()
// ------------------------------------------------------------------------
// Testing:
//   loadAppInfos()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("LOAD APP INFOS");

    typedef mqbi::Storage::AppInfos AppInfos;

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    {
        // No appIds.

        char*             p = static_cast<char*>(alloc->allocate(1));
        mqbs::MemoryBlock mb(p, 0);
        AppInfos          appIdKeyPairs(alloc);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadAppInfos(&appIdKeyPairs,
                                                      mb,
                                                      0));  // no appIds

        BMQTST_ASSERT_EQ(0u, appIdKeyPairs.size());

        alloc->deallocate(p);
    }

    {
        // 1 appId/appKey pair.

        const size_t appIdLen        = 13;
        const size_t paddedAppIdLen  = 16;
        const size_t numPaddingBytes = 3;
        const size_t totalSize = sizeof(mqbs::AppIdHeader) + paddedAppIdLen +
                                 mqbs::FileStoreProtocol::k_HASH_LENGTH;
        char*  p      = static_cast<char*>(alloc->allocate(totalSize));
        size_t offset = 0;

        // Append AppIdHeader.
        mqbs::AppIdHeader header;
        header.setAppIdLengthWords(paddedAppIdLen /
                                   bmqp::Protocol::k_WORD_SIZE);
        bsl::memcpy(p,
                    reinterpret_cast<const char*>(&header),
                    sizeof(mqbs::AppIdHeader));
        offset += sizeof(mqbs::AppIdHeader);

        // Append AppId.
        bsl::string appId(appIdLen, 'g', alloc);
        bsl::memcpy(p + offset, appId.c_str(), appIdLen);
        offset += appIdLen;

        // Append AppId padding.
        bmqp::ProtocolUtil::appendPaddingRaw(p + offset, numPaddingBytes);
        offset += numPaddingBytes;

        // Append AppKey (app hash to be precise).
        mqbu::StorageKey appKey(mqbu::StorageKey::BinaryRepresentation(),
                                "abcde");

        char appHash[mqbs::FileStoreProtocol::k_HASH_LENGTH] = {0};
        bsl::memcpy(appHash,
                    appKey.data(),
                    mqbu::StorageKey::e_KEY_LENGTH_BINARY);

        bsl::memcpy(p + offset,
                    appHash,
                    mqbs::FileStoreProtocol::k_HASH_LENGTH);

        // Test.
        mqbs::MemoryBlock mb(p, totalSize);
        AppInfos          appIdKeyPairs(alloc);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadAppInfos(&appIdKeyPairs,
                                                      mb,
                                                      1));  // 1 appId

        BMQTST_ASSERT_EQ(1U, appIdKeyPairs.size());
        BMQTST_ASSERT_EQ(appId, appIdKeyPairs.begin()->first);
        BMQTST_ASSERT_EQ(appKey, appIdKeyPairs.begin()->second);

        alloc->deallocate(p);
    }

    {
        // 6 appId/appKey pairs.
        const int numAppIds = 6;
        size_t    totalSize = 0;

        bsl::vector<size_t> appIdLenVec(alloc);
        bsl::vector<size_t> paddedAppIdLenVec(alloc);
        bsl::vector<size_t> numPaddingBytesVec(alloc);

        for (int n = 0; n < numAppIds; ++n) {
            size_t appIdLen = (n + 1) * 9 + 3;
            appIdLenVec.push_back(appIdLen);  // "random" value

            int    numPaddingBytes = 0;
            size_t paddedAppIdLen  = 4 *
                                    bmqp::ProtocolUtil::calcNumWordsAndPadding(
                                        &numPaddingBytes,
                                        appIdLen);
            paddedAppIdLenVec.push_back(paddedAppIdLen);
            numPaddingBytesVec.push_back(numPaddingBytes);

            totalSize += sizeof(mqbs::AppIdHeader) + paddedAppIdLen +
                         mqbs::FileStoreProtocol::k_HASH_LENGTH;
        }

        char*    p      = static_cast<char*>(alloc->allocate(totalSize));
        size_t   offset = 0;
        AppInfos expectedAppInfos(alloc);

        for (int n = 0; n < numAppIds; ++n) {
            // Append AppIdHeader.

            mqbs::MemoryBlock block(p + offset, sizeof(mqbs::AppIdHeader));
            mqbs::OffsetPtr<mqbs::AppIdHeader> headerPtr(block, 0);

            new (headerPtr.get()) mqbs::AppIdHeader;

            headerPtr->setAppIdLengthWords(paddedAppIdLenVec[n] /
                                           bmqp::Protocol::k_WORD_SIZE);
            offset += sizeof(mqbs::AppIdHeader);

            // Append AppId.

            bsl::string appId(appIdLenVec[n], static_cast<char>(n + 1), alloc);
            bsl::memcpy(p + offset, appId.c_str(), appIdLenVec[n]);
            offset += appIdLenVec[n];

            // Append AppId padding.
            bmqp::ProtocolUtil::appendPaddingRaw(p + offset,
                                                 numPaddingBytesVec[n]);
            offset += numPaddingBytesVec[n];

            // Append AppKey (app hash to be precise).
            char appKeyBuf[mqbu::StorageKey::e_KEY_LENGTH_BINARY] = {
                static_cast<char>(n + 1)};

            mqbu::StorageKey appKey(mqbu::StorageKey::BinaryRepresentation(),
                                    appKeyBuf);

            char appHash[mqbs::FileStoreProtocol::k_HASH_LENGTH] = {0};
            bsl::memcpy(appHash,
                        appKey.data(),
                        mqbu::StorageKey::e_KEY_LENGTH_BINARY);

            bsl::memcpy(p + offset,
                        appHash,
                        mqbs::FileStoreProtocol::k_HASH_LENGTH);

            AppInfos::value_type appInfo(bsl::string(appId, alloc),
                                         appKey,
                                         alloc);
            expectedAppInfos.insert(appInfo);
            offset += mqbs::FileStoreProtocol::k_HASH_LENGTH;
        }
        // Test.
        mqbs::MemoryBlock mb(p, totalSize);
        AppInfos          appIdKeyPairs(alloc);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadAppInfos(&appIdKeyPairs,
                                                      mb,
                                                      numAppIds));

        BMQTST_ASSERT_EQ(static_cast<size_t>(numAppIds), appIdKeyPairs.size());

        for (AppInfos::const_iterator cit = appIdKeyPairs.begin();
             cit != appIdKeyPairs.end();
             ++cit) {
            BMQTST_ASSERT_EQ(expectedAppInfos.count(cit->first), 1u);
        }

        alloc->deallocate(p);
    }

    // A well-formed single entry: an 'AppIdHeader', a one WORD appId and its
    // appKey.  Each case below corrupts one aspect of it.

    const unsigned int k_PADDED_APP_ID_LEN = bmqp::Protocol::k_WORD_SIZE;
    const unsigned int k_ENTRY_LEN         = sizeof(mqbs::AppIdHeader) +
                                     k_PADDED_APP_ID_LEN +
                                     mqbs::FileStoreProtocol::k_HASH_LENGTH;
    const unsigned int k_TRAILING_BYTES = 4;

    char* p = static_cast<char*>(
        alloc->allocate(k_ENTRY_LEN + k_TRAILING_BYTES));
    bsl::memset(p, 0, k_ENTRY_LEN + k_TRAILING_BYTES);

    mqbs::MemoryBlock                  entryBlock(p, k_ENTRY_LEN);
    mqbs::OffsetPtr<mqbs::AppIdHeader> entryHeader(entryBlock, 0);
    new (entryHeader.get()) mqbs::AppIdHeader();
    entryHeader->setAppIdLengthWords(k_PADDED_APP_ID_LEN /
                                     bmqp::Protocol::k_WORD_SIZE);

    p[sizeof(mqbs::AppIdHeader)] = 'a';  // AppId
    bmqp::ProtocolUtil::appendPaddingRaw(p + sizeof(mqbs::AppIdHeader) + 1, 3);
    p[sizeof(mqbs::AppIdHeader) + k_PADDED_APP_ID_LEN] = 'k';  // AppKey

    {
        // Sanity check.

        AppInfos appIdKeyPairs(alloc);

        BMQTST_ASSERT_EQ(
            0,
            mqbs::FileStoreProtocolUtil::loadAppInfos(&appIdKeyPairs,
                                                      entryBlock,
                                                      1));
        BMQTST_ASSERT_EQ(1U, appIdKeyPairs.size());
        BMQTST_ASSERT_EQ(bsl::string("a", alloc),
                         appIdKeyPairs.begin()->first);
    }

    {
        // Empty area.

        assertAppInfosRejected(mqbs::MemoryBlock(p, 0), 1, "empty area");
    }

    {
        // An 'AppIdHeader' truncated by one byte.

        assertAppInfosRejected(
            mqbs::MemoryBlock(p, sizeof(mqbs::AppIdHeader) - 1),
            1,
            "truncated AppIdHeader");
    }

    {
        // An appKey truncated by one byte.

        assertAppInfosRejected(mqbs::MemoryBlock(p, k_ENTRY_LEN - 1),
                               1,
                               "truncated appKey");
    }

    {
        // Bytes left over after the declared number of entries.

        mqbs::MemoryBlock mb(p, k_ENTRY_LEN + k_TRAILING_BYTES);
        AppInfos          appIdKeyPairs(alloc);

        BMQTST_ASSERT_NE(
            0,
            mqbs::FileStoreProtocolUtil::loadAppInfos(&appIdKeyPairs, mb, 1));
        BMQTST_ASSERT_EQ(1u, appIdKeyPairs.size());
    }

    {
        // A non-empty area declaring no appIds.

        assertAppInfosRejected(entryBlock, 0, "no declared appIds");
    }

    {
        // An invalid appId padding byte.

        p[sizeof(mqbs::AppIdHeader) + k_PADDED_APP_ID_LEN - 1] = 0;

        assertAppInfosRejected(entryBlock, 1, "invalid appId padding");

        bmqp::ProtocolUtil::appendPaddingRaw(p + sizeof(mqbs::AppIdHeader) + 1,
                                             3);
    }

    {
        // An appId which is all padding.

        bmqp::ProtocolUtil::appendPaddingRaw(p + sizeof(mqbs::AppIdHeader),
                                             k_PADDED_APP_ID_LEN);

        assertAppInfosRejected(entryBlock, 1, "empty appId");

        p[sizeof(mqbs::AppIdHeader)] = 'a';
        bmqp::ProtocolUtil::appendPaddingRaw(p + sizeof(mqbs::AppIdHeader) + 1,
                                             3);
    }

    {
        // An all-zero appKey.

        bsl::memset(p + sizeof(mqbs::AppIdHeader) + k_PADDED_APP_ID_LEN,
                    0,
                    mqbs::FileStoreProtocol::k_HASH_LENGTH);

        assertAppInfosRejected(entryBlock, 1, "null appKey");

        p[sizeof(mqbs::AppIdHeader) + k_PADDED_APP_ID_LEN] = 'k';
    }

    {
        // Zero 'appIdLengthWords'.

        entryHeader->setAppIdLengthWords(0);

        assertAppInfosRejected(entryBlock, 1, "zero appIdLengthWords");
    }

    {
        // An 'appIdLengthWords' overrunning the area.

        entryHeader->setAppIdLengthWords(0xFFFF);

        assertAppInfosRejected(entryBlock, 1, "appIdLengthWords overrun");
    }

    alloc->deallocate(p);
}

static void test8_calculateMd5Digest()
// ------------------------------------------------------------------------
// Testing:
//   calculateMd5Digest()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("CALCULATE MD5 DIGEST");

    bsl::string data("12345678901234567890",
                     bmqtst::TestHelperUtil::allocator());
    bsl::string md5("fd85e62d9beb45428771ec688418b271",
                    bmqtst::TestHelperUtil::allocator());
    bsl::string md5b(bmqtst::TestHelperUtil::allocator());
    bytesFromHex(&md5b, md5);

    bmqu::BlobPosition             startPos;
    bdlbb::PooledBlobBufferFactory myFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bdlbb::Blob blob(&myFactory, bmqtst::TestHelperUtil::allocator());
    blob.setLength(data.size());
    bsl::memcpy(blob.buffer(0).data(), data.c_str(), data.size());

    {
        // Empty buffer.
        BMQTST_ASSERT_FAIL(
            mqbs::FileStoreProtocolUtil::calculateMd5Digest(0,
                                                            blob,
                                                            startPos,
                                                            data.size()));
    }

    {
        // Empty blob.
        bdlde::Md5::Md5Digest buffer;

        int rc = mqbs::FileStoreProtocolUtil::calculateMd5Digest(
            &buffer,
            bdlbb::Blob(&myFactory, bmqtst::TestHelperUtil::allocator()),
            startPos,
            data.size());
        BMQTST_ASSERT_NE(0, rc);
    }

    {
        // startPos out of blob.
        bdlde::Md5::Md5Digest buffer;
        BMQTST_ASSERT_FAIL(mqbs::FileStoreProtocolUtil::calculateMd5Digest(
            &buffer,
            blob,
            bmqu::BlobPosition(0, data.size() + 1),
            data.size()));
        BMQTST_ASSERT_FAIL(mqbs::FileStoreProtocolUtil::calculateMd5Digest(
            &buffer,
            blob,
            bmqu::BlobPosition(1, 1),
            data.size()));
    }

    {
        // Zero Length.
        bdlde::Md5::Md5Digest buffer;
        BMQTST_ASSERT_FAIL(
            mqbs::FileStoreProtocolUtil::calculateMd5Digest(&buffer,
                                                            blob,
                                                            startPos,
                                                            0));
    }

    {
        // More than blob Length.
        bdlde::Md5::Md5Digest buffer;
        bool                  failed = false;
        try {
            mqbs::FileStoreProtocolUtil::calculateMd5Digest(&buffer,
                                                            blob,
                                                            startPos,
                                                            data.size() + 1);
        }
        catch (const BloombergLP::bsls::AssertTestException&) {
            failed = true;
        }
        BMQTST_ASSERT_EQ(true, failed);
    }

    {
        // Correct MD5
        bdlde::Md5::Md5Digest buffer;

        int rc = mqbs::FileStoreProtocolUtil::calculateMd5Digest(&buffer,
                                                                 blob,
                                                                 startPos,
                                                                 data.size());
        BMQTST_ASSERT_EQ(0, rc);
        bsl::string result(buffer.buffer(),
                           MD5_DIGEST_BYTES,
                           bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ(result, md5b);
    }

    {
        // Correct MD5 in few buffers
        const bsl::size_t bufferSize   = data.size() / 3;
        int               expected_num = data.size() / bufferSize;
        if (data.size() % bufferSize > 0) {
            ++expected_num;
        }
        bdlbb::PooledBlobBufferFactory myLittleFactory(
            bufferSize,
            bmqtst::TestHelperUtil::allocator());
        bdlbb::Blob chunkedBlob(&myLittleFactory,
                                bmqtst::TestHelperUtil::allocator());
        chunkedBlob.setLength(data.size());
        const int num = chunkedBlob.numBuffers();

        BMQTST_ASSERT_EQ(expected_num, num);
        for (int index = 0; index < num; ++index) {
            bsl::memcpy(chunkedBlob.buffer(index).data(),
                        data.c_str() + index * bufferSize,
                        bsl::min(bufferSize,
                                 data.size() - index * bufferSize));
        }

        bdlde::Md5::Md5Digest buffer;

        int rc = mqbs::FileStoreProtocolUtil::calculateMd5Digest(&buffer,
                                                                 chunkedBlob,
                                                                 startPos,
                                                                 data.size());
        BMQTST_ASSERT_EQ(0, rc);
        bsl::string result(buffer.buffer(),
                           MD5_DIGEST_BYTES,
                           bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ(result, md5b);
    }

    {
        // Concurrency
        Results correctMd5s(bmqtst::TestHelperUtil::allocator());
        correctMd5s.emplace(bsl::string("12345678901234567890",
                                        bmqtst::TestHelperUtil::allocator()),
                            bsl::string("fd85e62d9beb45428771ec688418b271",
                                        bmqtst::TestHelperUtil::allocator()));
        correctMd5s.emplace(bsl::string("15646546656965165468",
                                        bmqtst::TestHelperUtil::allocator()),
                            bsl::string("858d54d19e406ddf8442ece8340b41b9",
                                        bmqtst::TestHelperUtil::allocator()));
        correctMd5s.emplace(bsl::string("87849898267587856598",
                                        bmqtst::TestHelperUtil::allocator()),
                            bsl::string("dca72b4fe4319fdd40ae2153dac62c51",
                                        bmqtst::TestHelperUtil::allocator()));
        correctMd5s.emplace(bsl::string("77777777777777777777",
                                        bmqtst::TestHelperUtil::allocator()),
                            bsl::string("11f733c0934d3ec1977bf99eceaecdbb",
                                        bmqtst::TestHelperUtil::allocator()));
        correctMd5s.emplace(bsl::string("asdfdasfg456456d4489",
                                        bmqtst::TestHelperUtil::allocator()),
                            bsl::string("a5e05fd2340789b7ecf2c469e9e6fec7",
                                        bmqtst::TestHelperUtil::allocator()));
        const bsl::size_t numThreads = correctMd5s.size();

        bslmt::ThreadGroup threadGroup(bmqtst::TestHelperUtil::allocator());
        bslmt::Barrier     barrier(numThreads + 1);

        for (bsl::size_t i = 0; i < numThreads; ++i) {
            int rc = threadGroup.addThread(
                bdlf::BindUtil::bindS(bmqtst::TestHelperUtil::allocator(),
                                      &jobForThreadPool,
                                      &correctMd5s,
                                      &barrier));
            BMQTST_ASSERT_EQ(0, rc);
        }
        barrier.wait();
        threadGroup.joinAll();
    }
}

static void testN1_lastJournalSyncPointManyRecords()
// ------------------------------------------------------------------------
// LAST JOURNAL SYNC POINT WITH 2^32 RECORDS OR MORE
//
// Concerns:
//   'lastJournalSyncPoint' scans all the records of a journal holding 2^32
//   records or more, instead of looping forever over the last 2^32 records
//   because its record counter wraps around.
//
// Plan:
//   On 64-bit platforms, map 16 GiB of anonymous memory, left untouched
//   (so no memory is committed), as a journal of one-word records, i.e.,
//   2^32 + 2 records, with a valid sync point in its first record only.
//   Verify that 'lastJournalSyncPoint' returns the offset of that record.
//   Note that this test scans more than 2^32 records, which takes minutes
//   in a debug build, so it is not run by default.
//
// Testing:
//   lastJournalSyncPoint()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName(
        "LAST JOURNAL SYNC POINT WITH 2^32 RECORDS OR MORE");

#if defined(BSLS_PLATFORM_CPU_64_BIT) && defined(MAP_NORESERVE)
    using namespace mqbs;

    FileHeader        fileHeader;
    JournalFileHeader journalHeader;
    journalHeader.setRecordWords(1);

    const bsls::Types::Uint64 recordStartOffset =
        (fileHeader.headerWords() + journalHeader.headerWords()) *
        bmqp::Protocol::k_WORD_SIZE;
    const bsls::Types::Uint64 numRecords = (1ULL << 32) + 2;
    const bsls::Types::Uint64 fileSize   = recordStartOffset +
                                         numRecords *
                                             bmqp::Protocol::k_WORD_SIZE;

    // Leave room after the last record, which is read as a whole record.
    const bsls::Types::Uint64 mappingSize = fileSize + 4096;

    void* mapping = ::mmap(0,
                           mappingSize,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                           -1,
                           0);
    if (MAP_FAILED == mapping) {
        // Not enough address space on this host: nothing to test.
        return;  // RETURN
    }

    MemoryBlock          block(static_cast<char*>(mapping), mappingSize);
    MappedFileDescriptor mfd;
    mfd.setBlock(block);
    mfd.setFileSize(fileSize);

    // The only valid sync point is the first record.
    OffsetPtr<JournalOpRecord> rec(block, recordStartOffset);
    new (rec.get()) JournalOpRecord(JournalOpType::e_SYNCPOINT,
                                    SyncPointType::e_REGULAR,
                                    10000,  // seqNum
                                    10,     // primaryNodeId
                                    2,      // primaryLeaseId
                                    80,     // dataFilePos
                                    10,     // qlistFilePos
                                    RecordHeader::k_MAGIC);
    rec->header().setPrimaryLeaseId(1).setSequenceNumber(10);

    BMQTST_ASSERT_EQ(
        recordStartOffset,
        FileStoreProtocolUtil::lastJournalSyncPoint(mfd,
                                                    fileHeader,
                                                    journalHeader));

    ::munmap(mapping, mappingSize);
#endif
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    // One time app initialization.
    bsls::TimeUtil::initialize();

    switch (_testCase) {
    case 0:
    case 8: test8_calculateMd5Digest(); break;
    case 7: test7_loadAppInfos(); break;
    case 6: test6_hasValidQueueRecordMagic(); break;
    case 5: test5_loadUnpaddedLength(); break;
    case 4: test4_loadQueueRecordLayout(); break;
    case 3: test3_lastJournalSyncPoint(); break;
    case 2: test2_lastJournalRecord(); break;
    case 1: test1_hasBmqHeader(); break;
    case -1: testN1_lastJournalSyncPointManyRecords(); break;
    default: {
        cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << "\n";
        bmqtst::TestHelperUtil::testStatus() = -1;
    } break;
    }

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_DEF_ALLOC);
}
