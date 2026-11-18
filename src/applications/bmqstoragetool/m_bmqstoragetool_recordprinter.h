// Copyright 2014-2025 Bloomberg Finance L.P.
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

#ifndef INCLUDED_M_BMQSTORAGETOOL_RECORDPRINTER
#define INCLUDED_M_BMQSTORAGETOOL_RECORDPRINTER

//@PURPOSE: Provide utilities for printing journal file records for different
// formats.
//
//@CLASSES: m_bmqstoragetool::RecordPrinter::RecordDetailsPrinter
//
//@DESCRIPTION: 'm_bmqstoragetool::RecordPrinter' namespace provides classes
// and methods
// for printing journal file records details. These methods are enhanced
// versions of
// mqbs::FileStoreProtocolPrinter::printRecord() methods.

// BMQ
#include <m_bmqstoragetool_messagedetails.h>

// BDE
#include <bslma_allocator.h>

// MQB
#include <mqbc_clusterstateledgerprotocol.h>
#include <mqbs_filestoreprotocolprinter.h>
#include <mqbsi_ledger.h>

// BDE
#include <bsl_ostream.h>
#include <bsl_string.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bslma_allocator.h>

namespace BloombergLP {
namespace m_bmqstoragetool {

// =======================
// namespace RecordPrinter
// =======================

namespace RecordPrinter {

typedef bsl::vector<bsl::pair<bsls::Types::Uint64, mqbu::StorageKey> >
    AppsData;
// Vector of pairs of record counts and AppKey's

// ==========================
// class RecordDetailsPrinter
// ==========================

template <typename PRINTER_TYPE>
class RecordDetailsPrinter {
  private:
    bsl::ostream&                   d_ostream;
    bsl::vector<bsl::string>        d_fields;
    bslma::ManagedPtr<PRINTER_TYPE> d_printer_mp;
    bslma::Allocator*               d_allocator_p;

    // PRIVATE METHODS

    /// Print the specified message record `rec`.
    void printRecord(const RecordDetails<mqbs::MessageRecord>& rec);
    /// Print the specified confirm record `rec`.
    void printRecord(const RecordDetails<mqbs::ConfirmRecord>& rec);
    /// Print the specified delete record `rec`.
    void printRecord(const RecordDetails<mqbs::DeletionRecord>& rec);
    /// Print the specified queue operation record `rec`.
    void printRecord(const RecordDetails<mqbs::QueueOpRecord>& rec);
    /// Print the specified journal operation record `rec`.
    void printRecord(const RecordDetails<mqbs::JournalOpRecord>& rec);

    template <typename RECORD_TYPE>
    void printAppInfo(const RecordDetails<RECORD_TYPE>& rec);

    template <typename RECORD_TYPE>
    void printQueueInfo(const RecordDetails<RECORD_TYPE>& rec);

    template <typename RECORD_TYPE>
    void printCommonHeader(const RecordDetails<RECORD_TYPE>& details);

  public:
    // CREATORS
    RecordDetailsPrinter(bsl::ostream& stream, bslma::Allocator* allocator);

    // PUBLIC METHODS

    /// Print journal record details.
    template <typename RECORD_TYPE>
    void printRecordDetails(const RecordDetails<RECORD_TYPE>& rec);
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// --------------------
// RecordDetailsPrinter
// --------------------

template <typename PRINTER_TYPE>
RecordDetailsPrinter<PRINTER_TYPE>::RecordDetailsPrinter(
    std::ostream&     stream,
    bslma::Allocator* allocator)
: d_ostream(stream)
, d_fields(allocator)
, d_printer_mp()
, d_allocator_p(allocator)
{
    // NOTHING
}

template <typename PRINTER_TYPE>
template <typename RECORD_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printAppInfo(
    const RecordDetails<RECORD_TYPE>& rec)
{
    d_fields.emplace_back("AppKey");
    bmqu::MemOutStream appKeyStr(d_allocator_p);
    appKeyStr << rec.d_record.appKey();
    *d_printer_mp << appKeyStr.str();

    if (!rec.d_appId.empty()) {
        d_fields.emplace_back("AppId");
        *d_printer_mp << rec.d_appId;
    }
}

template <typename PRINTER_TYPE>
template <typename RECORD_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printQueueInfo(
    const RecordDetails<RECORD_TYPE>& rec)
{
    d_fields.emplace_back("QueueKey");
    bmqu::MemOutStream queueKeyStr(d_allocator_p);
    queueKeyStr << rec.d_record.queueKey();
    *d_printer_mp << queueKeyStr.str();
    if (!rec.d_queueUri.empty()) {
        d_fields.emplace_back("QueueUri");
        *d_printer_mp << rec.d_queueUri;
    }
}

template <typename PRINTER_TYPE>
void printDelimeter(bsl::ostream& ostream)
{
    ostream << ",\n";
}

template <>
inline void printDelimeter<bmqu::AlignedPrinter>(bsl::ostream& ostream)
{
    ostream << "\n";
}

template <typename PRINTER_TYPE>
template <typename RECORD_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printCommonHeader(
    const RecordDetails<RECORD_TYPE>& details)
{
    d_fields.clear();
    d_fields.reserve(15);
    d_fields.emplace_back("RecordType");
    d_fields.emplace_back("Index");
    d_fields.emplace_back("Offset");
    d_fields.emplace_back("PrimaryLeaseId");
    d_fields.emplace_back("SequenceNumber");
    d_fields.emplace_back("Timestamp");
    d_fields.emplace_back("Epoch");

    // The printer holds a reference to this vector, so appending fields
    // afterwards is safe; the reference stays valid even across reallocation.
    d_printer_mp.load(new (*d_allocator_p) PRINTER_TYPE(d_ostream, d_fields),
                      d_allocator_p);

    *d_printer_mp << details.d_record.header().type() << details.d_recordIndex
                  << details.d_recordOffset
                  << details.d_record.header().primaryLeaseId()
                  << details.d_record.header().sequenceNumber();

    bsls::Types::Uint64 epochValue = details.d_record.header().timestamp();
    bdlt::Datetime      datetime;
    const int rc = bdlt::EpochUtil::convertFromTimeT64(&datetime, epochValue);
    if (0 != rc) {
        *d_printer_mp << 0;
    }
    else {
        *d_printer_mp << datetime;
    }
    *d_printer_mp << epochValue;
}

template <typename PRINTER_TYPE>
template <typename RECORD_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printRecordDetails(
    const RecordDetails<RECORD_TYPE>& details)
{
    printCommonHeader(details);
    printRecord(details);
    d_printer_mp.reset();
}

template <typename PRINTER_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printRecord(
    const RecordDetails<mqbs::MessageRecord>& rec)
{
    printQueueInfo(rec);

    d_fields.emplace_back("FileKey");
    d_fields.emplace_back("RefCount");
    d_fields.emplace_back("MsgOffsetDwords");
    d_fields.emplace_back("GUID");
    d_fields.emplace_back("Crc32c");

    bmqu::MemOutStream fileKeyStr(d_allocator_p);
    fileKeyStr << rec.d_record.fileKey();

    *d_printer_mp << fileKeyStr.str() << rec.d_record.refCount()
                  << rec.d_record.messageOffsetDwords()
                  << rec.d_record.messageGUID() << rec.d_record.crc32c();

    if (!rec.d_payloadHex.empty()) {
        d_fields.emplace_back("Payload");
        *d_printer_mp << rec.d_payloadHex;
    }
}

template <typename PRINTER_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printRecord(
    const RecordDetails<mqbs::ConfirmRecord>& rec)
{
    printQueueInfo(rec);
    printAppInfo(rec);
    d_fields.emplace_back("GUID");
    *d_printer_mp << rec.d_record.messageGUID();
}

template <typename PRINTER_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printRecord(
    const RecordDetails<mqbs::DeletionRecord>& rec)
{
    printQueueInfo(rec);
    d_fields.emplace_back("DeletionFlag");
    d_fields.emplace_back("GUID");
    *d_printer_mp << rec.d_record.deletionRecordFlag()
                  << rec.d_record.messageGUID();
}

template <typename PRINTER_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printRecord(
    const RecordDetails<mqbs::QueueOpRecord>& rec)
{
    printQueueInfo(rec);
    printAppInfo(rec);
    d_fields.emplace_back("QueueOpType");
    *d_printer_mp << rec.d_record.type();

    if (mqbs::QueueOpType::e_CREATION == rec.d_record.type() ||
        mqbs::QueueOpType::e_ADDITION == rec.d_record.type()) {
        d_fields.emplace_back("QLIST OffsetWords");
        *d_printer_mp << rec.d_record.queueUriRecordOffsetWords();
    }
}

template <typename PRINTER_TYPE>
void RecordDetailsPrinter<PRINTER_TYPE>::printRecord(
    const RecordDetails<mqbs::JournalOpRecord>& rec)
{
    d_fields.emplace_back("JournalOpType");
    d_fields.emplace_back("SyncPointType");
    d_fields.emplace_back("SyncPtPrimaryLeaseId");
    d_fields.emplace_back("SyncPtSequenceNumber");
    d_fields.emplace_back("PrimaryNodeId");
    d_fields.emplace_back("DataFileOffsetDwords");

    *d_printer_mp << rec.d_record.type() << rec.d_record.syncPointType()
                  << rec.d_record.primaryLeaseId()
                  << rec.d_record.sequenceNum() << rec.d_record.primaryNodeId()
                  << rec.d_record.dataFileOffsetDwords();
}

}  // close namespace RecordPrinter

}  // close package namespace
}  // close enterprise namespace

#endif
