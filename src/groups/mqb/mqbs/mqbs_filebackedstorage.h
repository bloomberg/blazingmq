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

#ifndef INCLUDED_MQBS_FILEBACKEDSTORAGE
#define INCLUDED_MQBS_FILEBACKEDSTORAGE

//@PURPOSE: Provide a BlazingMQ storage backed by a file on disk.
//
//@CLASSES:
//  mqbs::FileBackedStorage:         BlazingMQ storage backed by a file on disk
//  mqbs::FileBackedStorageIterator: Iterator over a file-backed storage.
//
//@DESCRIPTION: 'mqbs::FileBackedStorage' provides a BlazingMQ storage backed
// by a file on disk; which can be iterated over with an
// 'mqbs::FileBackedStorageIterator'.

// MQB

#include <mqbconfm_messages.h>
#include <mqbi_storage.h>
#include <mqbs_datastore.h>
#include <mqbs_filestoreprotocol.h>
#include <mqbs_replicatedstorage.h>
#include <mqbs_virtualstoragecatalog.h>
#include <mqbstat_queuestats.h>
#include <mqbu_capacitymeter.h>
#include <mqbu_storagekey.h>

// BMQ
#include <bmqp_protocol.h>
#include <bmqp_schemalearner.h>
#include <bmqt_messageguid.h>
#include <bmqt_uri.h>

#include <bmqc_array.h>
#include <bmqc_orderedhashmapwithhistory.h>

// BDE
#include <ball_log.h>
#include <bdlbb_blob.h>
#include <bsl_cstddef.h>
#include <bsl_list.h>
#include <bsl_map.h>
#include <bsl_memory.h>
#include <bsl_ostream.h>
#include <bsl_string.h>
#include <bsl_utility.h>
#include <bslma_allocator.h>
#include <bslma_managedptr.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_assert.h>
#include <bsls_atomic.h>
#include <bsls_keyword.h>
#include <bsls_performancehint.h>
#include <bsls_types.h>

namespace BloombergLP {

// FORWARD DECLARATION
namespace mqbi {
class Queue;
}
namespace bmqma {
class CountingAllocatorStore;
}

namespace mqbs {

// =======================
// class FileBackedStorage
// =======================

/// Provide a BlazingMQ storage backed by a file on disk.
class FileBackedStorage BSLS_KEYWORD_FINAL : public ReplicatedStorage {
  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBS.FILEBACKEDSTORAGE");

    // FRIENDS
    friend class FileBackedStorageIterator;

    // PRIVATE CONSTANTS

    // The most probable number of records for each guid for priority queue.
    // Currently, the value is 2: one data record + one deletion record.
    // With last confirm optimization, we don't write a last confirm, and don't
    // count it here.
    // For fanout queues, the expected number of records is more than this:
    // one data record + (number of appIDs - 1) confirms + one deletion record,
    // where -1 due to last confirm optimization.
    static const size_t k_MOST_LIKELY_NUM_RECORDS = 2;

    // Return code of 'proposeDeletion' when a DELETION for the GUID is already
    // proposed.  Positive, so distinct from the 'writeDeletionRecord' errors.
    static const int k_ALREADY_PROPOSED = 1;

    // PRIVATE TYPES
    typedef bmqc::Array<DataStoreRecordHandle, k_MOST_LIKELY_NUM_RECORDS>
        RecordHandlesArray;

    struct Item {
        RecordHandlesArray d_array;
        unsigned int       d_refCount;  // Outstanding reference count

        /// CONFIRM records proposed for this GUID and not yet committed.
        /// Always zero outside Raft.  `d_refCount` only drops when a CONFIRM
        /// commits, so `d_refCount - d_pendingConfirms` is the number of apps
        /// that have yet to confirm.
        unsigned int d_pendingConfirms;

        /// Lease id under which a DELETION record for this GUID was proposed,
        /// 0 if none was.  On Raft the entry stays here until that record
        /// commits, so this is what stops a second DELETION being written in
        /// the meantime.  A record that never commits is truncated or dropped,
        /// which takes another node winning an election, so the next lease
        /// this node sweeps under cannot match a value left behind that way.
        unsigned int d_deletionProposedLeaseId;

        void reset();
    };

    struct AutoConfirm {
        // Transient state tracking auto-confirm status for the current
        // message being replicated or put.

        const mqbu::StorageKey      d_appKey;
        const DataStoreRecordHandle d_confirmRecordHandle;

        AutoConfirm(const mqbu::StorageKey&      appKey,
                    const DataStoreRecordHandle& confirmRecordHandle);

        const mqbu::StorageKey&      appKey();
        const DataStoreRecordHandle& confirmRecordHandle();
    };

    typedef bsl::list<AutoConfirm>      AutoConfirmHandles;
    typedef bsl::list<mqbu::StorageKey> AutoConfirmApps;

  public:
    // TYPES
    typedef mqbi::Storage::AppInfos AppInfos;

    typedef ReplicatedStorage::RecordHandles RecordHandles;

  private:
    // PRIVATE TYPES

    /// Must be a container in which iteration order is same as insertion
    /// order.
    typedef bmqc::OrderedHashMapWithHistory<
        bmqt::MessageGUID,
        bsl::shared_ptr<Item>,
        bslh::Hash<bmqt::MessageGUIDHashAlgo> >
        RecordHandleMap;

    typedef RecordHandleMap::iterator RecordHandleMapIter;

    typedef RecordHandleMap::const_iterator RecordHandleMapConstIter;

    typedef bsl::pair<RecordHandleMapIter, bool> InsertRc;

    typedef bsl::shared_ptr<bdlbb::Blob> BlobSp;

    typedef mqbi::Storage::StorageKeys StorageKeys;

  private:
    // DATA
    bslma::Allocator* d_allocator_p;

    /// The pointer to the record store for this partition.  Held, not owned.
    /// Is always not NULL.
    RecordStore* d_store_p;

    mqbu::StorageKey d_queueKey;

    mqbconfm::Storage d_config;

    bmqt::Uri d_queueUri;

    VirtualStorageCatalog d_virtualStorageCatalog;

    bsls::Types::Int64 d_ttlSeconds;

    mqbu::CapacityMeter d_capacityMeter;

    RecordHandleMap d_handles;
    // Each value in the map is an
    // 'bmqc::Array' of type 'RecordHandles'.
    // First handle in this vector *always*
    // points to the message record.

    RecordHandles d_queueOpRecordHandles;
    // List of handles to all QueueOpRecord
    // events associated with queue of this
    // storage.  First handle in this vector
    // *always* points to QueueOpRecord of type
    // 'CREATION'.  Apart from that, it will
    // contain 0 or more QueueOpRecords of type
    // 'PURGE', 0 or more QueueOpRecords of
    // type 'ADDITION' and 0 or 1 QueueOpRecord
    // of type 'DELETION'.  Also note that
    // records of type 'ADDITION' could be
    // present only if queue is in fanout mode.

    bsls::AtomicInt d_isEmpty;
    // Flag indicating if storage is empty.
    // This flag can be checked from any
    // thread..

    bmqp::SchemaLearner::Context d_schemaLearnerContext;
    // Context for replicated data.

    bool d_hasReceipts;

    bmqt::MessageGUID d_currentlyAutoConfirming;
    // Message being evaluated and possibly auto confirmed.

    /// Auto CONFIRMs waiting for 'processMessageRecord'
    AutoConfirmHandles d_autoConfirmHandles;

    /// Auto CONFIRMs waiting for 'put'
    AutoConfirmApps d_autoConfirmApps;

  private:
    // NOT IMPLEMENTED
    FileBackedStorage(const FileBackedStorage&) BSLS_KEYWORD_DELETED;
    FileBackedStorage&
    operator=(const FileBackedStorage&) BSLS_KEYWORD_DELETED;

  private:
    // PRIVATE MANIPULATORS

    /// Remove the message at the specified `it` from every container holding
    /// it, without writing any record: the apply half of a DELETION.  Erase
    /// its entry using the specified `now`, or leave its history retention to
    /// the map's own `gc` if `now` is 0.
    void removeMessage(RecordHandleMapIter it, bsls::Types::Int64 now);

    /// Write a DELETION record for the specified `guid`, whose entry is the
    /// specified `item`, with the specified `deletionFlag` and `timestamp`,
    /// and mark `item` as having a DELETION proposed.  Return 0 on success,
    /// `k_ALREADY_PROPOSED` without writing if `item` is already marked, or
    /// the `writeDeletionRecord` error, leaving `item` unmarked.  On success
    /// `item` may already be erased: on a single-node cluster the record
    /// commits inside the write and `processDeletionRecord` erases the entry.
    int proposeDeletion(Item*                    item,
                        const bmqt::MessageGUID& guid,
                        DeletionRecordFlag::Enum deletionFlag,
                        bsls::Types::Uint64      timestamp);

    /// Drop the staged auto CONFIRMs and the Apps collected for the message
    /// being put, whose message is going away.
    void clearAutoConfirming();

    /// Purge the App identified by the specified `appKey`, which must not be
    /// null.  If the specified `asPrimary` is `true`, write a DELETION for
    /// each message whose refCount the purge drops to zero.
    void purgeApp(const mqbu::StorageKey& appKey, bool asPrimary);

    /// Purge every message of this storage, keeping the dedup history.
    void purgeQueue();

    /// Clear the state created by 'selectForAutoConfirming'.
    void removeAutoConfirmHandles();

    /// Write AppPurgeRecord to the persistent data store for the App with
    /// specified `appKey` using the specified `timestamp`.  The specified
    /// `first` references the first (the oldest) message for this App.
    mqbi::StorageResult::Enum writeAppPurgeRecord(
        const bsls::Types::Uint64                        timestamp,
        const mqbu::StorageKey&                          appKey,
        const VirtualStorageCatalog::DataStreamIterator& first);

    /// Write AppDeletionRecord to the persistent data store for the App with
    /// specified `appKey` using the specified `timestamp`.
    mqbi::StorageResult::Enum
    writeAppDeletionRecord(const bsls::Types::Uint64 timestamp,
                           const mqbu::StorageKey&   appKey);

    /// Write QueuePurgeRecord to the persistent data store for with the
    /// specified `appKey` using the specified `timestamp`.  If the `appKey` is
    /// `mqbu::StorageKey::k_NULL_KEY`, the QueuePurgeRecord applies to the
    /// entire queue.  Otherwise, the specified `start` references the first
    /// (the  oldest) message for the App with the `appKey`.
    mqbi::StorageResult::Enum
    writePurgeRecordImpl(bsls::Types::Uint64         timestamp,
                         const mqbu::StorageKey&     appKey,
                         const DataStoreRecordHandle start);

    // PRIVATE ACCESSORS

    /// Return true if a DELETION record for the GUID of the specified `item`
    /// was proposed under the lease id `DataStore::writeHeadLeaseId` returns
    /// and has not committed.
    bool wasDeletionProposed(const Item& item) const;

    /// Callback function called by `d_capacityMeter` to log appllications
    /// subscription info into the specified `stream`.
    bsl::ostream& logAppsSubscriptionInfoCb(bsl::ostream& stream) const;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(FileBackedStorage,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Create a storage instance for the queue identified by the specified
    /// `queueUri` and `queueKey`, backed by the specified `dataStore`, and
    /// using the specified `config`, `parentCapacityMeter`, and
    /// `allocator`.
    FileBackedStorage(RecordStore*                   dataStore,
                      const bmqt::Uri&               queueUri,
                      const mqbu::StorageKey&        queueKey,
                      mqbi::Domain*                  domain,
                      const mqbconfm::Domain&        config,
                      bslma::Allocator*              allocator,
                      bmqma::CountingAllocatorStore* allocatorStore = 0);

    ~FileBackedStorage() BSLS_KEYWORD_OVERRIDE;

    // ACCESSORS

    /// Return the current configuration used by this storage. The behavior
    /// is undefined unless `configure` was successfully called.
    const mqbconfm::Storage& config() const BSLS_KEYWORD_OVERRIDE;

    /// Return true if storage is backed by a persistent data store,
    /// otherwise return false.
    bool isPersistent() const BSLS_KEYWORD_OVERRIDE;

    /// Return the queue this storage is associated with.
    /// Storage exists without a queue before `setQueue`.
    mqbi::Queue* queue() const BSLS_KEYWORD_OVERRIDE;

    /// Return the URI of the queue this storage is associated with.
    const bmqt::Uri& queueUri() const BSLS_KEYWORD_OVERRIDE;

    /// Return the queueKey associated with this storage instance.
    const mqbu::StorageKey& queueKey() const BSLS_KEYWORD_OVERRIDE;

    /// Return the number of messages in the virtual storage associated with
    /// the specified `appKey`.  If `appKey` is null, number of messages in
    /// the `physical` storage is returned.  Behavior is undefined if
    /// `appKey` is non-null but no virtual storage identified with it
    /// exists.
    bsls::Types::Int64
    numMessages(const mqbu::StorageKey& appKey) const BSLS_KEYWORD_OVERRIDE;

    /// Return the number of bytes in the virtual storage associated with
    /// the specified `appKey`. If `appKey` is null, number of bytes in the
    /// `physical` storage is returned. Behavior is undefined if
    /// `appKey` is non-null but no virtual storage identified with it
    /// exists.
    bsls::Types::Int64
    numBytes(const mqbu::StorageKey& appKey) const BSLS_KEYWORD_OVERRIDE;

    /// Return true if storage is empty.  This method can be invoked from
    /// any thread.
    bool isEmpty() const BSLS_KEYWORD_OVERRIDE;

    /// Return true if this storage has message with the specified
    /// `msgGUID`, false otherwise.
    bool
    hasMessage(const bmqt::MessageGUID& msgGUID) const BSLS_KEYWORD_OVERRIDE;

    /// Return `true` if the record of a message may still arrive, given the
    /// specified `raftIndex` from the PUSH.  Defers to the partition, which
    /// knows how far it has replicated.
    bool isPendingReplication(bsls::Types::Uint64 raftIndex) const
        BSLS_KEYWORD_OVERRIDE;

    /// Return `true` if this node leads the Raft partition of this storage or
    /// the partition is not on Raft, and `false` otherwise.
    bool isLeader() const BSLS_KEYWORD_OVERRIDE;

    /// @brief Retrieve a message and its metadata from this storage.
    ///
    /// @param[out] appData Loaded with the application data of the message.
    /// @param[out] options Loaded with the options of the message.
    /// @param[out] attributes Loaded with the attributes of the message.
    /// @param msgGUID The GUID of the message to retrieve.
    ///
    /// @return 0 on success, or a non-zero error code otherwise.
    mqbi::StorageResult::Enum
    get(bsl::shared_ptr<const bdlbb::Blob>* appData,
        bsl::shared_ptr<bdlbb::Blob>*       options,
        mqbi::StorageMessageAttributes*     attributes,
        const bmqt::MessageGUID& msgGUID) const BSLS_KEYWORD_OVERRIDE;

    /// Populate the specified `attributes` buffer with attributes of the
    /// message having the specified `msgGUID`.  Return zero on success or a
    /// non-zero error code on failure.
    mqbi::StorageResult::Enum
    get(mqbi::StorageMessageAttributes* attributes,
        const bmqt::MessageGUID&        msgGUID) const BSLS_KEYWORD_OVERRIDE;

    /// Return the number of virtual storages registered with this instance.
    int numVirtualStorages() const BSLS_KEYWORD_OVERRIDE;

    /// Return true if virtual storage identified by the specified 'appKey'
    /// exists, otherwise return false.  Load into the optionally specified
    /// 'appId' the appId associated with 'appKey' if the virtual storage
    /// exists, otherwise set it to 0.
    bool hasVirtualStorage(const mqbu::StorageKey& appKey,
                           bsl::string* appId = 0) const BSLS_KEYWORD_OVERRIDE;

    /// Return `true` if there was Replication Receipt for the specified
    /// `msgGUID`.
    bool
    hasReceipt(const bmqt::MessageGUID& msgGUID) const BSLS_KEYWORD_OVERRIDE;

    /// Return true if virtual storage identified by the specified 'appId'
    /// exists, otherwise return false.  Load into the optionally specified
    /// 'appKey' and 'ordinal' the appKey and ordinal associated with 'appId'
    /// if the virtual storage exists, otherwise set it to 0.
    bool
    hasVirtualStorage(const bsl::string& appId,
                      mqbu::StorageKey*  appKey = 0,
                      unsigned int* ordinal = 0) const BSLS_KEYWORD_OVERRIDE;

    /// Load into the specified 'buffer' the list of pairs of appId and appKey
    // for all the virtual storages registered with this instance.
    void
    loadVirtualStorageDetails(AppInfos* buffer) const BSLS_KEYWORD_OVERRIDE;

    /// Store in the specified 'msgSize' the size, in bytes, of the message
    /// having the specified 'msgGUID' if found and return success, or return
    /// a non-zero return code and leave 'msgSize' untouched if no message for
    /// the 'msgGUID' was found.
    mqbi::StorageResult::Enum getMessageSize(
        int*                     msgSize,
        const bmqt::MessageGUID& msgGUID) const BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS

    /// Configure this storage using the specified `config` and `limits`.
    /// Note that calling `configure` on an already configured storage should
    /// atomically reconfigure that storage with the new configuration.
    void configure(const mqbconfm::Storage& config,
                   const mqbconfm::Limits&  limits,
                   bsls::Types::Int64       messageTtl,
                   int maxDeliveryAttempts) BSLS_KEYWORD_OVERRIDE;

    /// Set the consistency level associated to this storage to the specified
    /// `value`.
    void
    setConsistency(const mqbconfm::Consistency& value) BSLS_KEYWORD_OVERRIDE;

    /// Return the resource capacity meter associated to this storage.
    mqbu::CapacityMeter* capacityMeter() BSLS_KEYWORD_OVERRIDE;

    void setQueue(mqbi::Queue* queue) BSLS_KEYWORD_OVERRIDE;

    /// Close this storage.
    void close() BSLS_KEYWORD_OVERRIDE;

    /// @brief Save a message into this storage and the associated virtual
    ///        storage.
    ///
    /// @param[in,out] attributes The message attributes; the storage layer
    ///                           may populate some of its fields.
    /// @param msgGUID The GUID of the message.
    /// @param appData The application data of the message.
    /// @param options The options of the message.
    /// @param[out] out If not zero, loaded with the created
    ///                 `DataStreamMessage`.
    ///
    /// @return 0 on success, or a non-zero error code otherwise.
    mqbi::StorageResult::Enum
    put(mqbi::StorageMessageAttributes*           attributes,
        const bmqt::MessageGUID&                  msgGUID,
        const bsl::shared_ptr<const bdlbb::Blob>& appData,
        const bsl::shared_ptr<bdlbb::Blob>&       options,
        mqbi::DataStreamMessage** out = 0) BSLS_KEYWORD_OVERRIDE;

    /// Get an iterator for data stored in the virtual storage identified by
    /// the specified 'appKey'.
    /// If the 'appKey' is null, the returned  iterator can iterate states of
    /// all Apps; otherwise, the iterator can iterate states of the App
    /// corresponding to the 'appKey'.
    bslma::ManagedPtr<mqbi::StorageIterator>
    getIterator(const mqbu::StorageKey& appKey) BSLS_KEYWORD_OVERRIDE;

    /// Load into the specified 'out' an iterator for data stored in the
    /// virtual storage initially pointing to the message associated with the
    /// specified 'msgGUID'.
    /// If the 'appKey' is null, the returned  iterator can iterate states of
    /// all Apps; otherwise, the iterator can iterate states of the App
    /// corresponding to the 'appKey'.
    /// Return zero on success, and a non-zero code if 'msgGUID' was not
    /// found in the storage.
    mqbi::StorageResult::Enum
    getIterator(bslma::ManagedPtr<mqbi::StorageIterator>* out,
                const mqbu::StorageKey&                   appKey,
                const bmqt::MessageGUID& msgGUID) BSLS_KEYWORD_OVERRIDE;

    /// Update the App state corresponding to the specified 'msgGUID' and the
    /// specified 'appKey' in the DataStream.  Decrement the reference count of
    /// the message identified by the 'msgGUID', and record the CONFIRM in the
    /// storage.
    /// Return one of the return codes from:
    /// * e_SUCCESS          : success
    /// * e_GUID_NOT_FOUND      : 'msgGUID' was not found
    /// * e_ZERO_REFERENCES     : message refCount has become zero
    /// * e_NON_ZERO_REFERENCES : message refCount is still not zero
    /// * e_WRITE_FAILURE       : failed to record this event in storage
    ///
    /// Behavior is undefined unless there is an App with the 'appKey'.
    ///
    /// On CONFIRM, the caller of 'confirm' is responsible to follow with
    /// 'remove' call.  'releaseRef' is an alternative way to remove message in
    /// one call.
    mqbi::StorageResult::Enum
    confirm(const bmqt::MessageGUID& msgGUID,
            const mqbu::StorageKey&  appKey,
            bsls::Types::Int64       timestamp,
            bool                     onReject = false) BSLS_KEYWORD_OVERRIDE;

    /// Decrement the reference count of the message identified by the
    /// `msgGUID`.  If the resulting value is zero and the specified
    /// `asPrimary` is `true`, delete the message data and record the event in
    /// the storage.
    /// Return one of the return codes from:
    /// * e_GUID_NOT_FOUND      : 'msgGUID' was not found
    /// * e_INVALID_OPERATION   : the value is invalid (already zero)
    /// * e_ZERO_REFERENCES     : message refCount has become zero
    /// * e_NON_ZERO_REFERENCE  : message refCount is still not zero
    ///
    /// On CONFIRM, the caller of 'confirm' is responsible to follow with
    /// 'remove' call.  'releaseRef' is an alternative way to remove message in
    /// one call.
    mqbi::StorageResult::Enum
    releaseRef(const bmqt::MessageGUID& msgGUID,
               bool asPrimary = true) BSLS_KEYWORD_OVERRIDE;

    /// Remove from the storage the message having the specified 'msgGUID'
    /// and store it's size, in bytes, in the optionally specified 'msgSize'.
    /// Record the event in the storage.
    /// Return 0 on success, or a non-zero return code if the 'msgGUID' was not
    /// found or if has failed to record this event in storage.
    ///
    /// On CONFIRM, the caller of 'confirm' is responsible to follow with
    /// 'remove' call.  'releaseRef' is an alternative way to remove message in
    /// one call.
    mqbi::StorageResult::Enum remove(const bmqt::MessageGUID& msgGUID,
                                     int* msgSize = 0) BSLS_KEYWORD_OVERRIDE;

    /// Remove all messages from this storage for the App identified by the
    /// specified 'appKey' if 'appKey' is not null.  Otherwise, remove messages
    /// for all Apps.  Record the event in the storage.
    /// Return one of the return codes from:
    /// * e_SUCCESS          : success
    /// * e_WRITE_FAILURE    : failed to record this event in storage
    /// * e_APPKEY_NOT_FOUND : Invalid 'appKey' specified
    mqbi::StorageResult::Enum
    removeAll(const mqbu::StorageKey& appKey) BSLS_KEYWORD_OVERRIDE;

    /// Flush any buffered replication messages to the peers.  Behaviour is
    /// undefined unless this cluster node is the primary for this partition.
    void flushStorage() BSLS_KEYWORD_OVERRIDE;

    /// Attempt to garbage-collect messages for which TTL has expired.
    /// @param currentTimeUtc The current time.
    /// @param secondsFromEpoch The time in seconds from the epoch start.
    /// @param limit The maximum number of messages to expire, negative value
    /// means "no limit".
    /// @return The number of expired messages.
    int gcExpiredMessages(const bdlt::Datetime& currentTimeUtc,
                          bsls::Types::Uint64   secondsFromEpoch,
                          int limit = -1) BSLS_KEYWORD_OVERRIDE;

    /// Garbage collect a batch of expired messages from the deduplication
    /// history, using the specified `now` as the current timestamp.
    void gcHistory(bsls::Types::Int64 now) BSLS_KEYWORD_OVERRIDE;

    /// Create, if it doesn't exist already, a virtual storage instance with
    /// the specified `appId` and `appKey`.  Return zero upon success and a
    /// non-zero value otherwise, and populate the specified
    /// `errorDescription` with a brief reason in case of failure.  Behavior
    /// is undefined unless `appId` is non-empty and `appKey` is non-null.
    int
    addVirtualStorage(bsl::ostream&           errorDescription,
                      const bsl::string&      appId,
                      const mqbu::StorageKey& appKey) BSLS_KEYWORD_OVERRIDE;

    /// Remove the virtual storage identified by the specified `appKey`.  The
    /// specified `asPrimary` indicates if this storage need to write Purge
    /// record in the case of persistent storage.
    /// Return true if a virtual storage with `appKey` was found and
    /// deleted, false if a virtual storage with `appKey` does not exist.
    /// Behavior is undefined unless `appKey` is non-null.  Note that this
    /// method will delete the virtual storage, and any reference to it will
    /// become invalid after this method returns.
    bool removeVirtualStorage(const mqbu::StorageKey& appKey,
                              bool asPrimary) BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS (for mqbs::ReplicatedStorage)
    void processMessageRecord(const bmqt::MessageGUID&     guid,
                              unsigned int                 msgLen,
                              unsigned int                 refCount,
                              const DataStoreRecordHandle& handle,
                              bool isOwn) BSLS_KEYWORD_OVERRIDE;

    void processConfirmRecord(const bmqt::MessageGUID&     guid,
                              const mqbu::StorageKey&      appKey,
                              ConfirmReason::Enum          reason,
                              const DataStoreRecordHandle& handle,
                              bool isOwn) BSLS_KEYWORD_OVERRIDE;

    void
    processDeletionRecord(const bmqt::MessageGUID& guid) BSLS_KEYWORD_OVERRIDE;

    void undoCapacity(unsigned int msgLen) BSLS_KEYWORD_OVERRIDE;

    void undoConfirm(const bmqt::MessageGUID& guid,
                     const mqbu::StorageKey&  appKey) BSLS_KEYWORD_OVERRIDE;

    void undoDeletion(const bmqt::MessageGUID& guid) BSLS_KEYWORD_OVERRIDE;

    int writeAppRemoval(const mqbu::StorageKey& appKey) BSLS_KEYWORD_OVERRIDE;

    void addQueueOpRecordHandle(const DataStoreRecordHandle& handle)
        BSLS_KEYWORD_OVERRIDE;

    void purge(const mqbu::StorageKey& appKey,
               bool                    asPrimary) BSLS_KEYWORD_OVERRIDE;

    /// Empty this storage, dedup history included; see
    /// `mqbs::ReplicatedStorage::clear`.
    void clear() BSLS_KEYWORD_OVERRIDE;

    void selectForAutoConfirming(const bmqt::MessageGUID& msgGUID)
        BSLS_KEYWORD_OVERRIDE;
    void autoConfirm(const mqbu::StorageKey& appKey) BSLS_KEYWORD_OVERRIDE;
    /// The sequence of calls is 'startAutoConfirming', then zero or more
    /// 'autoConfirm', then 'put' - all for the same specified 'msgGUID'.
    /// 'autoConfirm' replicates ephemeral auto CONFIRM for the specified
    /// 'appKey' in persistent storage.
    /// Any other sequence removes auto CONFIRMs.
    /// Auto-confirmed Apps do not PUSH the message.

    void setPrimary() BSLS_KEYWORD_OVERRIDE;

    /// Calculate offsets of all Apps (after recovery) in the data stream.
    /// An App offset is the number of messages older than the App.
    void calibrate() BSLS_KEYWORD_OVERRIDE;

    // ACCESSORS (for mqbs::ReplicatedStorage)
    int partitionId() const BSLS_KEYWORD_OVERRIDE;

    const RecordHandles& queueOpRecordHandles() const BSLS_KEYWORD_OVERRIDE;

    bool isStrongConsistency() const BSLS_KEYWORD_OVERRIDE;

    /// Return the number of auto confirmed Apps for the current message.
    unsigned int numAutoConfirms() const BSLS_KEYWORD_OVERRIDE;
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// -----------------------
// FileBackedStorage::Item
// -----------------------

inline void FileBackedStorage::Item::reset()
{
    d_array.clear();
    d_refCount                = 0;
    d_pendingConfirms         = 0;
    d_deletionProposedLeaseId = 0;
}

inline FileBackedStorage::AutoConfirm::AutoConfirm(
    const mqbu::StorageKey&      appKey,
    const DataStoreRecordHandle& confirmRecordHandle)
: d_appKey(appKey)
, d_confirmRecordHandle(confirmRecordHandle)
{
    // NOTHING
}

inline const mqbu::StorageKey& FileBackedStorage::AutoConfirm::appKey()
{
    return d_appKey;
}

inline const DataStoreRecordHandle&
FileBackedStorage::AutoConfirm::confirmRecordHandle()
{
    return d_confirmRecordHandle;
}

// -----------------
// FileBackedStorage
// -----------------

// MANIPULATORS
inline mqbi::Queue* FileBackedStorage::queue() const
{
    return d_virtualStorageCatalog.queue();
}

inline int FileBackedStorage::addVirtualStorage(bsl::ostream& errorDescription,
                                                const bsl::string&      appId,
                                                const mqbu::StorageKey& appKey)
{
    return d_virtualStorageCatalog.addVirtualStorage(errorDescription,
                                                     appId,
                                                     appKey);
}

// ACCESSORS
inline const mqbconfm::Storage& FileBackedStorage::config() const
{
    return d_config;
}

inline bool FileBackedStorage::isPersistent() const
{
    return true;
}

inline mqbu::CapacityMeter* FileBackedStorage::capacityMeter()
{
    return &d_capacityMeter;
}

inline const bmqt::Uri& FileBackedStorage::queueUri() const
{
    return d_queueUri;
}

inline const mqbu::StorageKey& FileBackedStorage::queueKey() const
{
    return d_queueKey;
}

inline bsls::Types::Int64
FileBackedStorage::numMessages(const mqbu::StorageKey& appKey) const
{
    if (appKey.isNull()) {
        return d_capacityMeter.messages();  // RETURN
    }

    return d_virtualStorageCatalog.numMessages(appKey);
}

inline bsls::Types::Int64
FileBackedStorage::numBytes(const mqbu::StorageKey& appKey) const
{
    if (appKey.isNull()) {
        return d_capacityMeter.bytes();  // RETURN
    }

    return d_virtualStorageCatalog.numBytes(appKey);
}

inline bool FileBackedStorage::isEmpty() const
{
    // executed by *ANY* thread

    // On Raft, 'put' reserves capacity for a message until the record of the
    // message commits ('processMessageRecord') or the proposal is undone
    // ('undoCapacity').  This is to avoid reporting a queue as empty while a
    // message for the queue is proposed.
    return 1 == d_isEmpty.loadRelaxed() &&
           0 == d_capacityMeter.messagesReserved();
}

inline bool
FileBackedStorage::hasMessage(const bmqt::MessageGUID& msgGUID) const
{
    return 1 == d_handles.count(msgGUID);
}

inline bool
FileBackedStorage::isPendingReplication(bsls::Types::Uint64 raftIndex) const
{
    return d_store_p->isPendingReplication(raftIndex);
}

inline bool FileBackedStorage::isLeader() const
{
    return !d_store_p->isRaft() || d_store_p->isLeader();
}

inline mqbi::StorageResult::Enum
FileBackedStorage::getMessageSize(int*                     msgSize,
                                  const bmqt::MessageGUID& msgGUID) const
{
    RecordHandleMap::const_iterator it = d_handles.find(msgGUID);
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(it == d_handles.end())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        *msgSize = 0;
        return mqbi::StorageResult::e_GUID_NOT_FOUND;  // RETURN
    }

    const RecordHandlesArray& handles = it->second->d_array;
    BSLS_ASSERT_SAFE(!handles.empty());
    *msgSize = static_cast<int>(d_store_p->getMessageLenRaw(handles[0]));

    return mqbi::StorageResult::e_SUCCESS;
}

inline int FileBackedStorage::partitionId() const
{
    return d_store_p->partitionId();
}

inline const ReplicatedStorage::RecordHandles&
FileBackedStorage::queueOpRecordHandles() const
{
    return d_queueOpRecordHandles;
}

inline bool FileBackedStorage::isStrongConsistency() const
{
    return !d_hasReceipts;
}

inline int FileBackedStorage::numVirtualStorages() const
{
    return d_virtualStorageCatalog.numVirtualStorages();
}

inline bool
FileBackedStorage::hasVirtualStorage(const mqbu::StorageKey& appKey,
                                     bsl::string*            appId) const
{
    return d_virtualStorageCatalog.hasVirtualStorage(appKey, appId);
}

inline bool FileBackedStorage::hasVirtualStorage(const bsl::string& appId,
                                                 mqbu::StorageKey*  appKey,
                                                 unsigned int* ordinal) const
{
    return d_virtualStorageCatalog.hasVirtualStorage(appId, appKey, ordinal);
}

inline void
FileBackedStorage::loadVirtualStorageDetails(AppInfos* buffer) const
{
    return d_virtualStorageCatalog.loadVirtualStorageDetails(buffer);
}

inline unsigned int FileBackedStorage::numAutoConfirms() const
{
    return static_cast<unsigned int>(d_autoConfirmApps.size());
}

}  // close package namespace
}  // close enterprise namespace

#endif
