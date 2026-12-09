/// \file RPageStorage.cxx
/// \author Jakob Blomer <jblomer@cern.ch>
/// \date 2018-10-04

/*************************************************************************
 * Copyright (C) 1995-2019, Rene Brun and Fons Rademakers.               *
 * All rights reserved.                                                  *
 *                                                                       *
 * For the licensing terms see $ROOTSYS/LICENSE.                         *
 * For the list of contributors see $ROOTSYS/README/CREDITS.             *
 *************************************************************************/

#include <ROOT/RPageStorage.hxx>
#include <ROOT/RPageStorageFile.hxx>
#include <ROOT/RColumn.hxx>
#include <ROOT/RFieldBase.hxx>
#include <ROOT/RLogger.hxx>
#include <ROOT/RNTupleAttrUtils.hxx>
#include <ROOT/RNTupleDescriptor.hxx>
#include <ROOT/RNTupleMetrics.hxx>
#include <ROOT/RNTupleModel.hxx>
#include <ROOT/RNTupleSerialize.hxx>
#include <ROOT/RNTupleUtils.hxx>
#include <ROOT/RNTupleZip.hxx>
#include <ROOT/RPageAllocator.hxx>
#include <ROOT/RPageSinkBuf.hxx>
#include <ROOT/StringUtils.hxx>
#ifdef R__ENABLE_DAOS
#include <ROOT/RPageStorageDaos.hxx>
#endif
#ifdef R__ENABLE_S3
#include <ROOT/RPageStorageS3.hxx>
#endif

#include <Compression.h>
#include <TError.h>

#ifdef R__HAS_SPECTRA8
#include "ZipSpectra8.h"
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

using ROOT::Internal::RClusterDescriptorBuilder;
using ROOT::Internal::RClusterGroupDescriptorBuilder;
using ROOT::Internal::RColumnDescriptorBuilder;
using ROOT::Internal::RColumnElementBase;
using ROOT::Internal::RExtraTypeInfoDescriptorBuilder;

using ROOT::Internal::RNTupleAttrSetDescriptorBuilder;

using ROOT::Internal::RCluster;
using ROOT::Internal::ROnDiskPage;
using ROOT::Internal::ROnDiskPageMap;

using ROOT::Experimental::Detail::RNTupleAtomicCounter;
using ROOT::Experimental::Detail::RNTupleAtomicTimer;
using ROOT::Experimental::Detail::RNTupleCalcPerf;
using ROOT::Experimental::Detail::RNTupleMetrics;
using ROOT::Experimental::Detail::RNTupleTickCounter;

void ROOT::Internal::RPageSource::RActivePhysicalColumns::Insert(ROOT::DescriptorId_t physicalColumnId,
                                                                 RColumnElementBase::RIdentifier elementId)
{
   auto [itr, _] = fColumnInfos.emplace(physicalColumnId, std::vector<RColumnInfo>());
   for (auto &columnInfo : itr->second) {
      if (columnInfo.fElementId == elementId) {
         columnInfo.fRefCounter++;
         return;
      }
   }
   itr->second.emplace_back(RColumnInfo{elementId, 1});
}

void ROOT::Internal::RPageSource::RActivePhysicalColumns::Erase(ROOT::DescriptorId_t physicalColumnId,
                                                                RColumnElementBase::RIdentifier elementId)
{
   auto itr = fColumnInfos.find(physicalColumnId);
   R__ASSERT(itr != fColumnInfos.end());
   for (std::size_t i = 0; i < itr->second.size(); ++i) {
      if (itr->second[i].fElementId != elementId)
         continue;

      itr->second[i].fRefCounter--;
      if (itr->second[i].fRefCounter == 0) {
         itr->second.erase(itr->second.begin() + i);
         if (itr->second.empty()) {
            fColumnInfos.erase(itr);
         }
      }
      break;
   }
}

ROOT::Internal::RCluster::ColumnSet_t ROOT::Internal::RPageSource::RActivePhysicalColumns::ToColumnSet() const
{
   RCluster::ColumnSet_t result;
   for (const auto &[physicalColumnId, _] : fColumnInfos)
      result.insert(physicalColumnId);
   return result;
}

bool ROOT::Internal::RPageSource::REntryRange::IntersectsWith(const ROOT::RClusterDescriptor &clusterDesc) const
{
   if (fFirstEntry == ROOT::kInvalidNTupleIndex) {
      /// Entry range unset, we assume that the entry range covers the complete source
      return true;
   }

   if (clusterDesc.GetNEntries() == 0)
      return true;
   if ((clusterDesc.GetFirstEntryIndex() + clusterDesc.GetNEntries()) <= fFirstEntry)
      return false;
   if (clusterDesc.GetFirstEntryIndex() >= (fFirstEntry + fNEntries))
      return false;
   return true;
}

ROOT::Internal::RPageSource::RPageSource(std::string_view name, const ROOT::RNTupleReadOptions &options)
   : fClusterPool(*this, ROOT::Internal::RNTupleReadOptionsManip::GetClusterBunchSize(options)),
     fPagePool(*this),
     fNTupleName(name),
     fOptions(options),
     fMetrics("")
{
}

ROOT::Internal::RPageSource::~RPageSource() {}

std::unique_ptr<ROOT::Internal::RPageSource>
ROOT::Internal::RPageSource::Create(std::string_view ntupleName, std::string_view location,
                                    const ROOT::RNTupleReadOptions &options)
{
   if (ntupleName.empty()) {
      throw RException(R__FAIL("empty RNTuple name"));
   }
   if (location.empty()) {
      throw RException(R__FAIL("empty storage location"));
   }
   if (location.find("daos://") == 0)
#ifdef R__ENABLE_DAOS
      return std::make_unique<ROOT::Experimental::Internal::RPageSourceDaos>(ntupleName, location, options);
#else
      throw RException(R__FAIL("This RNTuple build does not support DAOS."));
#endif

   if (ROOT::StartsWith(location, "ntpl+s3+http://") || ROOT::StartsWith(location, "ntpl+s3+https://")) {
#ifdef R__ENABLE_S3
      return std::make_unique<ROOT::Experimental::Internal::RPageSourceS3>(ntupleName, location, options);
#else
      throw RException(R__FAIL("This RNTuple build does not support S3. Rebuild ROOT with the 'curl' "
                               "cmake option enabled (-Dcurl=ON) to enable the S3 backend."));
#endif
   }

   return std::make_unique<ROOT::Internal::RPageSourceFile>(ntupleName, location, options);
}

ROOT::DescriptorId_t ROOT::Internal::RPageSource::AddColumn(DescriptorId_t fieldId, std::uint32_t columnIndex,
                                                            std::uint16_t representationIndex,
                                                            const RColumnElementBase::RIdentifier &elementIdentifier)
{
   auto physicalId = GetSharedDescriptorGuard()->FindPhysicalColumnId(fieldId, columnIndex, representationIndex);
   R__ASSERT(physicalId != ROOT::kInvalidDescriptorId);
   fActivePhysicalColumns.Insert(physicalId, elementIdentifier);
   return physicalId;
}

void ROOT::Internal::RPageSource::DropColumn(DescriptorId_t physicalColumnId,
                                             const RColumnElementBase::RIdentifier &elementIdentifier)
{
   fActivePhysicalColumns.Erase(physicalColumnId, elementIdentifier);
}

void ROOT::Internal::RPageSource::SetEntryRange(const REntryRange &range)
{
   if ((range.fFirstEntry + range.fNEntries) > GetNEntries()) {
      throw RException(R__FAIL("invalid entry range"));
   }
   fEntryRange = range;
}

void ROOT::Internal::RPageSource::LoadStructure()
{
   if (!fHasStructure)
      LoadStructureImpl();
   fHasStructure = true;
}

void ROOT::Internal::RPageSource::Attach(RNTupleSerializer::EDescriptorDeserializeMode mode)
{
   if (fIsAttached)
      return;

   fDeserializationMode = mode;

   LoadStructure();

   {
      auto descGuard = GetExclDescriptorGuard();
      descGuard.MoveIn(AttachImpl());
      fStructureBuffer.Reset();

      RegisterCompressionProfiles(*descGuard);

      NTupleSize_t sumClusterCount = 0;
      fCumulativeClusterCounts.reserve(descGuard->GetNClusterGroups());
      for (const auto &cgDesc : descGuard->GetClusterGroupIterable()) {
         sumClusterCount += cgDesc.GetNClusters();
         fCumulativeClusterCounts.emplace_back(sumClusterCount);
      }
   }

   if (fOptions.GetMetadataMode() == RNTupleReadOptions::EMetadataMode::kEager)
      LoadAllPageLists();

   fIsAttached = true;
}

void ROOT::Internal::RPageSource::LoadAllPageLists()
{
   auto descGuard = GetExclDescriptorGuard();

   for (const auto &cgDesc : descGuard->GetClusterGroupIterable()) {
      LoadPageList(cgDesc.GetId(), descGuard);
   }
   // By clearing the access sequence with all page lists loaded, we make EnsureClusterDetails() always take the
   // fast path that doesn't try further maintaining the list.
   fClusterGroupAccessSequence.clear();
}

void ROOT::Internal::RPageSource::LoadPageList(DescriptorId_t clusterGroupId, const RExclDescriptorGuard &exclGuard)
{
   const auto &cgDesc = exclGuard->GetClusterGroupDescriptor(clusterGroupId);
   if (cgDesc.HasClusterDetails())
      return;

   auto buffer =
      MakeUninitArray<unsigned char>(cgDesc.GetPageListLength() + cgDesc.GetPageListLocator().GetNBytesOnStorage());
   auto zipBuffer = buffer.get() + cgDesc.GetPageListLength();
   LoadPageListImpl(cgDesc.GetPageListLocator(), zipBuffer);
   RNTupleDecompressor::Unzip(zipBuffer, cgDesc.GetPageListLocator().GetNBytesOnStorage(), cgDesc.GetPageListLength(),
                              buffer.get());
   RNTupleSerializer::DeserializePageList(buffer.get(), cgDesc.GetPageListLength(), cgDesc.GetId(), *exclGuard,
                                          fDeserializationMode);
}

std::unique_ptr<ROOT::Internal::RPageSource> ROOT::Internal::RPageSource::Clone() const
{
   auto clone = CloneImpl();
   if (fIsAttached) {
      clone->GetExclDescriptorGuard().MoveIn(GetSharedDescriptorGuard()->Clone());
      clone->fHasStructure = true;
      clone->fIsAttached = true;
      clone->fDeserializationMode = fDeserializationMode;
      clone->fCumulativeClusterCounts = fCumulativeClusterCounts;
   }
   return clone;
}

ROOT::Internal::RPageSource::RAnyDescriptorGuard
ROOT::Internal::RPageSource::EnsureClusterDetails(DescriptorId_t cgId, RAnyDescriptorGuard descGuard)
{
   assert(descGuard.IsValid());
   if (cgId == kInvalidDescriptorId)
      return descGuard;

   // After LoadAllPages(), itrSeq == fClusterGroupAccessSequence.begin() == fClusterGroupAccessSequence.end()
   auto itrSeq = std::find(fClusterGroupAccessSequence.begin(), fClusterGroupAccessSequence.end(), cgId);

   if (descGuard->GetClusterGroupDescriptor(cgId).HasClusterDetails() &&
       (itrSeq == fClusterGroupAccessSequence.begin())) {
      return descGuard;
   }

   descGuard.Release();

   auto exclGuard = GetExclDescriptorGuard();

   itrSeq = std::find(fClusterGroupAccessSequence.begin(), fClusterGroupAccessSequence.end(), cgId);

   if (exclGuard->GetClusterGroupDescriptor(cgId).HasClusterDetails()) {
      // Either between releasing the shared guard and acquiring the exclusive guard the cluster group details appeared
      // or the cluster group details were present initially but we need to update the access sequence.
      assert(itrSeq != fClusterGroupAccessSequence.end());
      fClusterGroupAccessSequence.erase(itrSeq);
      fClusterGroupAccessSequence.push_front(cgId);
      return exclGuard;
   }

   assert(itrSeq == fClusterGroupAccessSequence.end());
   const auto nClusterGroups = fClusterGroupAccessSequence.size();
   const auto clusterGroupBudget = Internal::RNTupleReadOptionsManip::GetClusterGroupBudget(fOptions);
   assert(clusterGroupBudget > 0);
   if ((nClusterGroups >= clusterGroupBudget) && (nClusterGroups > fPinnedClusterGroups.size())) {
      // Remove as many cluster group details as necessary to allow for adding one more and still staying within
      // the budget. Take into account, however, that pinned cluster groups cannot be removed.
      auto nRemove = std::min(nClusterGroups - fPinnedClusterGroups.size(), nClusterGroups - clusterGroupBudget + 1);
      // We iterate from the back to the front of the list, in reverse order of last access (i.e.: starting from the
      // least recently used), and we skip pinned cluster groups.
      for (auto lru = fClusterGroupAccessSequence.rbegin(); nRemove > 0;) {
         if (fPinnedClusterGroups.count(*lru) > 0) {
            ++lru;
            continue;
         }
         exclGuard->DropClusterGroupDetails(*lru);
         // The forward iterator corresponding to the reverse iterator lru is prev(lru.base).
         // After removal, next points to the element following the removed one. All other iterators are invalid.
         auto next = fClusterGroupAccessSequence.erase(std::prev(lru.base()));
         // make_reverse_iterator brings lru back to the element before the removed one
         lru = std::make_reverse_iterator(next);
         nRemove--;
      };
      assert(fClusterGroupAccessSequence.size() > 0);
   }
   fClusterGroupAccessSequence.push_front(cgId);

   LoadPageList(cgId, exclGuard);

   return exclGuard;
}

ROOT::DescriptorId_t ROOT::Internal::RPageSource::FindClusterGroupId(DescriptorId_t clusterId) const
{
   // We use `cluster + 1` because fCumulativeClusterCounts stores the cumulative _number_ of clusters and not
   // the last cluster IDs.
   auto iter = std::lower_bound(fCumulativeClusterCounts.begin(), fCumulativeClusterCounts.end(), clusterId + 1);
   if (iter == fCumulativeClusterCounts.end())
      return kInvalidDescriptorId;
   return std::distance(fCumulativeClusterCounts.begin(), iter);
}

ROOT::NTupleSize_t ROOT::Internal::RPageSource::GetNEntries()
{
   return GetSharedDescriptorGuard()->GetNEntries();
}

ROOT::NTupleSize_t ROOT::Internal::RPageSource::GetNElements(ROOT::DescriptorId_t physicalColumnId)
{
   auto sharedGuard = GetSharedDescriptorGuard();
   if (sharedGuard->GetNClusters() == 0)
      return 0;

   const auto lastClusterGroupId = sharedGuard->GetNClusterGroups() - 1;
   auto descGuard = EnsureClusterDetails(lastClusterGroupId, std::move(sharedGuard));

   const auto &cgDesc = descGuard->GetClusterGroupDescriptor(lastClusterGroupId);
   const auto &cd = descGuard->GetClusterDescriptor(cgDesc.GetClusterIds().back());
   R__ASSERT(cd.ContainsColumn(physicalColumnId));

   const auto &columnRange = cd.GetColumnRange(physicalColumnId);
   return columnRange.GetFirstElementIndex() + columnRange.GetNElements();
}

void ROOT::Internal::RPageSource::PinCluster(ROOT::DescriptorId_t clusterId)
{
   fPinnedClusters.insert(clusterId);
   ++fPinnedClusterGroups[FindClusterGroupId(clusterId)];
}

void ROOT::Internal::RPageSource::UnpinCluster(ROOT::DescriptorId_t clusterId)
{
   fPinnedClusters.erase(clusterId);
   auto itr = fPinnedClusterGroups.find(FindClusterGroupId(clusterId));
   assert(itr != fPinnedClusterGroups.end() && itr->second > 0);
   if (--itr->second == 0)
      fPinnedClusterGroups.erase(itr);
}

ROOT::Internal::RPageSource::RAnyDescriptorGuard
ROOT::Internal::RPageSource::FindNextClusterId(ROOT::DescriptorId_t clusterId, ROOT::DescriptorId_t &nextId)
{
   // At the cost of an additional cluster descriptor lock, we could use a more general approach that looks for the
   // cluster containing the entry index after the last entry of the current cluster.
   // At the moment, however, we know that cluster IDs are consecutive and clusters are not sharded.
   auto sharedGuard = GetSharedDescriptorGuard();
   assert(clusterId < sharedGuard->GetNClusters());
   nextId = clusterId + 1;
   if (nextId == sharedGuard->GetNClusters()) {
      nextId = kInvalidDescriptorId;
      return sharedGuard;
   }
   return EnsureClusterDetails(FindClusterGroupId(nextId), std::move(sharedGuard));
}

ROOT::Internal::RPageSource::RAnyDescriptorGuard
ROOT::Internal::RPageSource::FindClusterId(ROOT::NTupleSize_t entryIdx, ROOT::DescriptorId_t &cid)
{
   cid = ROOT::kInvalidDescriptorId;
   RAnyDescriptorGuard descGuard = GetSharedDescriptorGuard();

   if (descGuard->GetNClusterGroups() == 0)
      return descGuard;

   // Binary search in the cluster group list, followed by a binary search in the clusters of that cluster group

   const auto cgIter = descGuard->GetClusterGroupIterable().begin();
   std::size_t cgLeft = 0;
   std::size_t cgRight = descGuard->GetNClusterGroups() - 1;
   while (cgLeft <= cgRight) {
      const std::size_t cgMidpoint = (cgLeft + cgRight) / 2;
      const auto &cgDesc = *(cgIter + cgMidpoint);

      if (cgDesc.GetMinEntry() > entryIdx) {
         R__ASSERT(cgMidpoint > 0);
         cgRight = cgMidpoint - 1;
         continue;
      }

      if (cgDesc.GetMinEntry() + cgDesc.GetEntrySpan() <= entryIdx) {
         cgLeft = cgMidpoint + 1;
         continue;
      }

      // Binary search in the current cluster group; since we already checked the element range boundaries,
      // the element must be in that cluster group.
      const auto tgtClusterGroupId = cgDesc.GetId();
      descGuard = EnsureClusterDetails(tgtClusterGroupId, std::move(descGuard));

      const auto &clusterIds = descGuard->GetClusterGroupDescriptor(tgtClusterGroupId).GetClusterIds();
      std::size_t clusterLeft = 0;
      std::size_t clusterRight = clusterIds.size() - 1;
      while (clusterLeft <= clusterRight) {
         const std::size_t clusterMidpoint = (clusterLeft + clusterRight) / 2;
         const auto &clusterDesc = descGuard->GetClusterDescriptor(clusterIds[clusterMidpoint]);

         if (clusterDesc.GetFirstEntryIndex() > entryIdx) {
            R__ASSERT(clusterMidpoint > 0);
            clusterRight = clusterMidpoint - 1;
            continue;
         }

         if (clusterDesc.GetFirstEntryIndex() + clusterDesc.GetNEntries() <= entryIdx) {
            clusterLeft = clusterMidpoint + 1;
            continue;
         }

         cid = clusterIds[clusterMidpoint];
         return descGuard;
      }
      R__ASSERT(false);
   }
   return descGuard;
}

namespace {

// Searches the index of a column in a certain cluster group. If the column index is found, returns the list
// of cluster IDs in that group. Otherwise, increment or decrement the given clusterGroupId to indicate to which
// side of the cluster groups the search should continue.
const std::vector<ROOT::DescriptorId_t> *
SearchInClusterGroup(ROOT::DescriptorId_t physicalColumnId, ROOT::NTupleSize_t index,
                     ROOT::DescriptorId_t &clusterGroupId, ROOT::Internal::RPageSource::RAnyDescriptorGuard &descGuard)
{
   const auto &clusterIds = descGuard->GetClusterGroupDescriptor(clusterGroupId).GetClusterIds();
   R__ASSERT(!clusterIds.empty());

   const auto &firstColumnRange = descGuard->GetClusterDescriptor(clusterIds.front()).GetColumnRange(physicalColumnId);
   if (firstColumnRange.GetFirstElementIndex() > index) {
      // Look into previous cluster groups
      R__ASSERT(clusterGroupId > 0);
      clusterGroupId--;
      return nullptr;
   }

   const auto &lastColumnRange = descGuard->GetClusterDescriptor(clusterIds.back()).GetColumnRange(physicalColumnId);
   if ((lastColumnRange.GetFirstElementIndex() + lastColumnRange.GetNElements()) <= index) {
      // Look into the following cluster groups (if applicable)
      if (++clusterGroupId == descGuard->GetNClusterGroups())
         clusterGroupId = ROOT::kInvalidDescriptorId;
      return nullptr;
   }

   return &clusterIds;
}

// Binary search in the sorted list clusterIdList. The caller has to ensure that the index of the given column
// is in fact in the list of provided cluster IDs.
ROOT::DescriptorId_t FindClusterIdInList(ROOT::DescriptorId_t physicalColumnId, ROOT::NTupleSize_t index,
                                         const std::vector<ROOT::DescriptorId_t> &clusterIds,
                                         ROOT::Internal::RPageSource::RAnyDescriptorGuard &descGuard)
{
   std::size_t clusterLeft = 0;
   std::size_t clusterRight = clusterIds.size() - 1;
   while (clusterLeft <= clusterRight) {
      const std::size_t clusterMidpoint = (clusterLeft + clusterRight) / 2;
      const auto clusterId = clusterIds[clusterMidpoint];
      const auto &columnRange = descGuard->GetClusterDescriptor(clusterId).GetColumnRange(physicalColumnId);

      if (columnRange.Contains(index)) {
         return clusterId;
      }

      if (columnRange.GetFirstElementIndex() > index) {
         R__ASSERT(clusterMidpoint > 0);
         clusterRight = clusterMidpoint - 1;
         continue;
      }

      if (columnRange.GetFirstElementIndex() + columnRange.GetNElements() <= index) {
         clusterLeft = clusterMidpoint + 1;
         continue;
      }
   }

   R__ASSERT(false);
   return ROOT::kInvalidDescriptorId;
}

} // anonymous namespace

ROOT::Internal::RPageSource::RAnyDescriptorGuard
ROOT::Internal::RPageSource::FindClusterId(DescriptorId_t physicalColumnId, NTupleSize_t index, DescriptorId_t &cid)
{
   cid = ROOT::kInvalidDescriptorId;
   RAnyDescriptorGuard descGuard = GetSharedDescriptorGuard();

   if (descGuard->GetNClusterGroups() == 0)
      return descGuard;

   // Shortcuts: most cases do not require a full binary search in the list of cluster groups.

   // Case 1: look around the last used cluster
   const std::vector<DescriptorId_t> *clusterIds = nullptr;
   const DescriptorId_t cgGuess =
      ((index == 0) || (fLastUsedCluster == kInvalidDescriptorId)) ? 0 : FindClusterGroupId(fLastUsedCluster);
   DescriptorId_t cgHint = cgGuess;
   // Try twice: if the column index is not found in the cluster group of the last used cluster, cgHint will point
   // to the adjacent cluster group either preceeding or following the cluster group and we'll try again.
   for (int i = 0; i < 2; ++i) {
      descGuard = EnsureClusterDetails(cgHint, std::move(descGuard));
      if ((clusterIds = SearchInClusterGroup(physicalColumnId, index, cgHint, descGuard))) {
         cid = FindClusterIdInList(physicalColumnId, index, *clusterIds, descGuard);
         return descGuard;
      }
      if (cgHint == kInvalidDescriptorId)
         return descGuard;
   }
   assert(cgHint != cgGuess);

   // Case 2: look into the pinned cluster groups
   // We expect only few pinned cluster groups, so we do a linear search with pruning
   const bool isRightSided = cgHint > cgGuess; // whether to look to the right or to the left of cgHint (cgGuess)
   for (auto [cgPinned, _] : fPinnedClusterGroups) {
      if (isRightSided && (cgPinned < cgHint)) {
         // Skip the left side of pinned cluster groups if we already know the column index cannot be here
         continue;
      } else if (!isRightSided && (cgPinned > cgHint)) {
         // Prune the search on the right side of pinned cluster groups
         break;
      }

      descGuard = EnsureClusterDetails(cgPinned, std::move(descGuard));
      cgHint = cgPinned;
      if ((clusterIds = SearchInClusterGroup(physicalColumnId, index, cgHint, descGuard))) {
         cid = FindClusterIdInList(physicalColumnId, index, *clusterIds, descGuard);
         return descGuard;
      }

      if (cgHint < cgPinned) {
         // No point in moving further to the right of the pinned cluster groups
         break;
      }
   }

   // Case 3: top-level columns can use the entry-based search
   const auto &columnDesc = descGuard->GetColumnDescriptor(physicalColumnId);
   if (columnDesc.GetIndex() == 0) {
      // Start search with the parent field of the current column
      auto fieldId = descGuard->GetFieldDescriptor(columnDesc.GetFieldId()).GetParentId();
      while (fieldId != descGuard->GetFieldZeroId()) {
         const auto &fieldDesc = descGuard->GetFieldDescriptor(fieldId);
         if ((fieldDesc.GetStructure() != ENTupleStructure::kPlain) &&
             (fieldDesc.GetStructure() != ENTupleStructure::kRecord)) {
            break;
         }
         fieldId = fieldDesc.GetParentId();
      }
      if (fieldId == descGuard->GetFieldZeroId()) {
         descGuard.Release();
         return FindClusterId(index, cid);
      }
   }

   // Binary search in the cluster group list, followed by a binary search in the clusters of that cluster group
   // We could use the information from the shortcut search to restrict the left and right borders further.
   // Left out for simplicity.

   std::size_t cgLeft = 0;
   std::size_t cgRight = descGuard->GetNClusterGroups() - 1;
   while (cgLeft <= cgRight) {
      const std::size_t cgMidpoint = (cgLeft + cgRight) / 2;
      descGuard = EnsureClusterDetails(cgMidpoint, std::move(descGuard));

      cgHint = cgMidpoint;
      clusterIds = SearchInClusterGroup(physicalColumnId, index, cgHint, descGuard);

      if (clusterIds) {
         cid = FindClusterIdInList(physicalColumnId, index, *clusterIds, descGuard);
         break;
      }

      if (cgHint == ROOT::kInvalidDescriptorId) {
         break;
      } else if (cgHint < cgMidpoint) {
         // Look into the lower half of cluster groups
         cgRight = cgMidpoint - 1;
      } else {
         // Look into the upper half of cluster groups
         cgLeft = cgMidpoint + 1;
      }
   }
   return descGuard;
}

void ROOT::Internal::RPageSource::UnzipCluster(RCluster *cluster)
{
   if (!fTaskScheduler)
      return;

   RNTupleAtomicTimer timer(fCounters->fTimeWallUnzip, fCounters->fTimeCpuUnzip);

   const auto clusterId = cluster->GetId();
   auto descriptorGuard = EnsureClusterDetails(FindClusterGroupId(clusterId), GetSharedDescriptorGuard());
   const auto &clusterDescriptor = descriptorGuard->GetClusterDescriptor(clusterId);

   fPreloadedClusters[clusterDescriptor.GetFirstEntryIndex()] = clusterId;

   std::atomic<bool> foundChecksumFailure{false};

   const auto &columnsInCluster = cluster->GetAvailPhysicalColumns();

   std::vector<std::pair<Internal::RPage, Internal::RPagePool::RKey>> allPages;
   // We allocate the space for all the pages upfront so that the TBB tasks do not need to lock the vector.
   // In general, the number of uncompressed pages is larger than the number of sealed pages because we
   // may decompress the same page into different in-memory representations.
   std::size_t nPages = 0;
   // We run a short version of the main loop to determine the number of uncompressed pages
   for (const auto columnId : columnsInCluster) {
      if (fActivePhysicalColumns.HasColumnInfos(columnId)) {
         nPages += fActivePhysicalColumns.GetColumnInfos(columnId).size() *
                   clusterDescriptor.GetPageRange(columnId).GetPageInfos().size();
      }
   }
   allPages.resize(nPages);
   std::size_t iPage = 0;

   std::vector<std::unique_ptr<RColumnElementBase>> allElements;
   for (const auto columnId : columnsInCluster) {
      // By the time we unzip a cluster, the set of active columns may have already changed wrt. to the moment when
      // we requested reading the cluster. That doesn't matter much, we simply decompress what is now in the list
      // of active columns.
      if (!fActivePhysicalColumns.HasColumnInfos(columnId))
         continue;
      const auto &columnInfos = fActivePhysicalColumns.GetColumnInfos(columnId);
      const auto indexOffset = clusterDescriptor.GetColumnRange(columnId).GetFirstElementIndex();

      allElements.reserve(allElements.size() + columnInfos.size());
      for (const auto &info : columnInfos) {
         allElements.emplace_back(GenerateColumnElement(info.fElementId));
         const auto element = allElements.back().get();

         const auto &pageRange = clusterDescriptor.GetPageRange(columnId);
         std::uint64_t pageNo = 0;
         std::uint64_t firstInPage = 0;
         for (const auto &pi : pageRange.GetPageInfos()) {
            auto onDiskPage = cluster->GetOnDiskPage(ROnDiskPage::Key{columnId, pageNo});
            RSealedPage sealedPage;
            sealedPage.SetNElements(pi.GetNElements());
            sealedPage.SetHasChecksum(pi.HasChecksum());
            sealedPage.SetBufferSize(pi.GetLocator().GetNBytesOnStorage() +
                                     pi.HasChecksum() * RSealedPage::kNBytesPageChecksum);
            sealedPage.SetBuffer(onDiskPage->GetAddress());
            R__ASSERT(onDiskPage->GetSize() == sealedPage.GetBufferSize());

            auto taskFunc = [this, columnId, clusterId, firstInPage, sealedPage, element, iPage, indexOffset,
                             &foundChecksumFailure, &allPages]() {
               auto rv = UnsealPage(sealedPage, *element);
               if (!rv) {
                  foundChecksumFailure = true;
                  return;
               }
               auto newPage = rv.Unwrap();
               fCounters->fSzUnzip.Add(element->GetSize() * sealedPage.GetNElements());

               newPage.SetWindow(indexOffset + firstInPage,
                                 ROOT::Internal::RPage::RClusterInfo(clusterId, indexOffset));
               const ROOT::Internal::RPagePool::RKey keyPagePool{columnId, element->GetIdentifier().fInMemoryType};
               allPages[iPage] = std::make_pair(std::move(newPage), keyPagePool);
            };

            if (sealedPage.GetNElements() * element->GetSize() < kInlineDecompressionThreshold) {
               taskFunc();
            } else {
               fTaskScheduler->AddTask(taskFunc);
            }

            firstInPage += pi.GetNElements();
            pageNo++;
            iPage++;
         } // for all pages in column
      } // for all in-memory types of the column
   } // for all columns in cluster

   fTaskScheduler->Wait();
   fCounters->fNPageUnsealed.Add(nPages);

   if (foundChecksumFailure) {
      throw RException(R__FAIL("page checksum verification failed, data corruption detected"));
   }

   fPagePool.PreloadPageV(allPages);
}

void ROOT::Internal::RPageSource::PrepareLoadCluster(
   const RCluster::RKey &clusterKey, ROnDiskPageMap &pageZeroMap,
   const std::function<void(ROOT::DescriptorId_t, ROOT::NTupleSize_t, const ROOT::RClusterDescriptor::RPageInfo &)>
      &perPageFunc)
{
   auto descriptorGuard = EnsureClusterDetails(FindClusterGroupId(clusterKey.fClusterId), GetSharedDescriptorGuard());
   const auto &clusterDesc = descriptorGuard->GetClusterDescriptor(clusterKey.fClusterId);

   for (auto physicalColumnId : clusterKey.fPhysicalColumnSet) {
      if (clusterDesc.GetColumnRange(physicalColumnId).IsSuppressed())
         continue;

      const auto &pageRange = clusterDesc.GetPageRange(physicalColumnId);
      ROOT::NTupleSize_t pageNo = 0;
      for (const auto &pageInfo : pageRange.GetPageInfos()) {
         if (pageInfo.GetLocator().GetType() == RNTupleLocator::kTypePageZero) {
            pageZeroMap.Register(ROnDiskPage::Key{physicalColumnId, pageNo},
                                 ROnDiskPage(const_cast<void *>(ROOT::Internal::RPage::GetPageZeroBuffer()),
                                             pageInfo.GetLocator().GetNBytesOnStorage()));
         } else {
            perPageFunc(physicalColumnId, pageNo, pageInfo);
         }
         ++pageNo;
      }
   }
}

void ROOT::Internal::RPageSource::UpdateLastUsedCluster(ROOT::DescriptorId_t clusterId)
{
   if (fLastUsedCluster == clusterId)
      return;

   ROOT::NTupleSize_t firstEntryIndex = kInvalidNTupleIndex;
   {
      auto descGuard = EnsureClusterDetails(FindClusterGroupId(clusterId), GetSharedDescriptorGuard());
      firstEntryIndex = descGuard->GetClusterDescriptor(clusterId).GetFirstEntryIndex();
   }
   auto itr = fPreloadedClusters.begin();
   while ((itr != fPreloadedClusters.end()) && (itr->first < firstEntryIndex)) {
      if (fPinnedClusters.count(itr->second) > 0) {
         ++itr;
      } else {
         fPagePool.Evict(itr->second);
         itr = fPreloadedClusters.erase(itr);
      }
   }
   std::size_t poolWindow = 0;
   while ((itr != fPreloadedClusters.end()) &&
          (poolWindow < 2 * ROOT::Internal::RNTupleReadOptionsManip::GetClusterBunchSize(fOptions))) {
      ++itr;
      ++poolWindow;
   }
   while (itr != fPreloadedClusters.end()) {
      if (fPinnedClusters.count(itr->second) > 0) {
         ++itr;
      } else {
         fPagePool.Evict(itr->second);
         itr = fPreloadedClusters.erase(itr);
      }
   }

   fLastUsedCluster = clusterId;
}

void ROOT::Internal::RPageSource::LoadSealedPage(ROOT::DescriptorId_t physicalColumnId, RNTupleLocalIndex localIndex,
                                                 RSealedPage &sealedPage)
{
   const auto clusterId = localIndex.GetClusterId();

   ROOT::RClusterDescriptor::RPageInfo pageInfo;
   {
      auto descriptorGuard = EnsureClusterDetails(FindClusterGroupId(clusterId), GetSharedDescriptorGuard());
      const auto &clusterDescriptor = descriptorGuard->GetClusterDescriptor(clusterId);
      pageInfo = clusterDescriptor.GetPageRange(physicalColumnId).Find(localIndex.GetIndexInCluster());
   }

   assert(pageInfo.GetLocator().GetType() != RNTupleLocator::kTypePageZero);

   sealedPage.SetBufferSize(pageInfo.GetLocator().GetNBytesOnStorage() +
                            pageInfo.HasChecksum() * RSealedPage::kNBytesPageChecksum);
   sealedPage.SetNElements(pageInfo.GetNElements());
   sealedPage.SetHasChecksum(pageInfo.HasChecksum());

   if (!sealedPage.GetBuffer())
      return;

   LoadSealedPageImpl(pageInfo.GetLocator(), sealedPage);
   sealedPage.VerifyChecksumIfEnabled().ThrowOnError();
}

ROOT::Internal::RPageRef
ROOT::Internal::RPageSource::LoadZeroPage(const RPageSummary &pageSummary, const RColumnElementBase &elem)
{
   const auto &pageInfo = pageSummary.fPageInfo;
   assert(pageInfo.GetLocator().GetType() == RNTupleLocator::kTypePageZero);

   const auto elemInMemoryType = elem.GetIdentifier().fInMemoryType;

   auto pageZero = fPageAllocator.NewPage(elem.GetSize(), pageInfo.GetNElements());
   pageZero.GrowUnchecked(pageInfo.GetNElements());
   std::memset(pageZero.GetBuffer(), 0, pageZero.GetNBytes());
   pageZero.SetWindow(pageSummary.fColumnOffset + pageInfo.GetFirstElementIndex(),
                      RPage::RClusterInfo(pageSummary.fClusterId, pageSummary.fColumnOffset));
   return fPagePool.RegisterPage(std::move(pageZero), RPagePool::RKey{pageSummary.fPhysicalColumnId, elemInMemoryType});
}

ROOT::Internal::RPageRef
ROOT::Internal::RPageSource::LoadPageFromSummary(const RPageSummary &pageSummary, const RColumnElementBase &elem)
{
   if (pageSummary.fPageInfo.GetLocator().GetType() == RNTupleLocator::kTypeUnknown) {
      throw RException(R__FAIL("tried to read a page with an unknown locator"));
   } else if (pageSummary.fPageInfo.GetLocator().GetType() == RNTupleLocator::kTypePageZero) {
      return LoadZeroPage(pageSummary, elem);
   }

   const auto &columnId = pageSummary.fPhysicalColumnId;
   const auto &clusterId = pageSummary.fClusterId;
   const auto &pageInfo = pageSummary.fPageInfo;

   const auto elemInMemoryType = elem.GetIdentifier().fInMemoryType;

   UpdateLastUsedCluster(clusterId);

   RSealedPage sealedPage;
   sealedPage.SetNElements(pageInfo.GetNElements());
   sealedPage.SetHasChecksum(pageInfo.HasChecksum());
   sealedPage.SetBufferSize(pageInfo.GetLocator().GetNBytesOnStorage() +
                            pageInfo.HasChecksum() * RSealedPage::kNBytesPageChecksum);
   std::unique_ptr<unsigned char[]> directReadBuffer; // only used if cluster pool is turned off

   if (fOptions.GetClusterCache() == ROOT::RNTupleReadOptions::EClusterCache::kOff) {
      directReadBuffer = MakeUninitArray<unsigned char>(sealedPage.GetBufferSize());
      sealedPage.SetBuffer(directReadBuffer.get());
      LoadSealedPageImpl(pageInfo.GetLocator(), sealedPage);

      fCounters->fNPageRead.Inc();
      fCounters->fNRead.Inc();
      fCounters->fSzReadPayload.Add(sealedPage.GetBufferSize());
   } else {
      if (!fCurrentCluster || (fCurrentCluster->GetId() != clusterId) || !fCurrentCluster->ContainsColumn(columnId))
         fCurrentCluster = fClusterPool.GetCluster(clusterId, fActivePhysicalColumns.ToColumnSet());
      R__ASSERT(fCurrentCluster->ContainsColumn(columnId));

      // The cluster pool may have unzipped the required page into the page pool
      auto cachedPageRef = fPagePool.GetPage(ROOT::Internal::RPagePool::RKey{columnId, elemInMemoryType},
                                             RNTupleLocalIndex(clusterId, pageInfo.GetFirstElementIndex()));
      if (!cachedPageRef.Get().IsNull())
         return cachedPageRef;

      ROnDiskPage::Key key(columnId, pageInfo.GetPageNumber());
      auto onDiskPage = fCurrentCluster->GetOnDiskPage(key);
      R__ASSERT(onDiskPage && (sealedPage.GetBufferSize() == onDiskPage->GetSize()));
      sealedPage.SetBuffer(onDiskPage->GetAddress());
   }

   ROOT::Internal::RPage newPage;
   {
      RNTupleAtomicTimer timer(fCounters->fTimeWallUnzip, fCounters->fTimeCpuUnzip);
      newPage = UnsealPage(sealedPage, elem).Unwrap();
      fCounters->fSzUnzip.Add(elem.GetSize() * pageInfo.GetNElements());
   }

   newPage.SetWindow(pageSummary.fColumnOffset + pageInfo.GetFirstElementIndex(),
                     ROOT::Internal::RPage::RClusterInfo(clusterId, pageSummary.fColumnOffset));
   fCounters->fNPageUnsealed.Inc();

   return fPagePool.RegisterPage(std::move(newPage), RPagePool::RKey{columnId, elemInMemoryType});
}

ROOT::Internal::RPageRef ROOT::Internal::RPageSource::LoadPage(DescriptorId_t physicalColumnId,
                                                               const RColumnElementBase &elem,
                                                               ROOT::NTupleSize_t globalIndex)
{
   const ROOT::Internal::RPagePool::RKey poolKey{physicalColumnId, elem.GetIdentifier().fInMemoryType};
   auto cachedPageRef = fPagePool.GetPage(poolKey, globalIndex);
   if (!cachedPageRef.Get().IsNull()) {
      UpdateLastUsedCluster(cachedPageRef.Get().GetClusterInfo().GetId());
      return cachedPageRef;
   }

   RPageSummary pageSummary;
   {
      pageSummary.fPhysicalColumnId = physicalColumnId;
      auto descriptorGuard = FindClusterId(physicalColumnId, globalIndex, pageSummary.fClusterId);

      if (pageSummary.fClusterId == ROOT::kInvalidDescriptorId)
         throw RException(R__FAIL("entry with index " + std::to_string(globalIndex) + " out of bounds"));

      const auto &clusterDescriptor = descriptorGuard->GetClusterDescriptor(pageSummary.fClusterId);
      const auto &columnRange = clusterDescriptor.GetColumnRange(physicalColumnId);
      if (columnRange.IsSuppressed())
         return ROOT::Internal::RPageRef();

      pageSummary.fColumnOffset = columnRange.GetFirstElementIndex();
      R__ASSERT(pageSummary.fColumnOffset <= globalIndex);
      pageSummary.fPageInfo =
         clusterDescriptor.GetPageRange(physicalColumnId).Find(globalIndex - pageSummary.fColumnOffset);
   }

   return LoadPageFromSummary(pageSummary, elem);
}

ROOT::Internal::RPageRef ROOT::Internal::RPageSource::LoadPage(DescriptorId_t physicalColumnId,
                                                               const RColumnElementBase &elem,
                                                               RNTupleLocalIndex localIndex)
{
   const auto clusterId = localIndex.GetClusterId();

   const ROOT::Internal::RPagePool::RKey poolKey{physicalColumnId, elem.GetIdentifier().fInMemoryType};
   auto cachedPageRef = fPagePool.GetPage(poolKey, localIndex);
   if (!cachedPageRef.Get().IsNull()) {
      UpdateLastUsedCluster(clusterId);
      return cachedPageRef;
   }

   if (clusterId == kInvalidDescriptorId)
      throw RException(R__FAIL("entry out of bounds"));

   RPageSummary pageSummary;
   {
      auto descriptorGuard = EnsureClusterDetails(FindClusterGroupId(clusterId), GetSharedDescriptorGuard());
      const auto &clusterDescriptor = descriptorGuard->GetClusterDescriptor(clusterId);
      const auto &columnRange = clusterDescriptor.GetColumnRange(physicalColumnId);
      if (columnRange.IsSuppressed())
         return ROOT::Internal::RPageRef();

      pageSummary.fPhysicalColumnId = physicalColumnId;
      pageSummary.fClusterId = clusterId;
      pageSummary.fColumnOffset = columnRange.GetFirstElementIndex();
      pageSummary.fPageInfo = clusterDescriptor.GetPageRange(physicalColumnId).Find(localIndex.GetIndexInCluster());
   }

   return LoadPageFromSummary(pageSummary, elem);
}

void ROOT::Internal::RPageSource::EnableDefaultMetrics(const std::string &prefix)
{
   fMetrics = RNTupleMetrics(prefix);
   fMetrics.ObserveMetrics(fClusterPool.GetMetrics());
   fMetrics.ObserveMetrics(fPagePool.GetMetrics());
   fCounters = std::make_unique<RCounters>(RCounters{
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("nReadV", "", "number of vector read requests"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("nRead", "", "number of byte ranges read"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("szReadPayload", "B", "volume read from storage (required)"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("szReadOverhead", "B", "volume read from storage (overhead)"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("szUnzip", "B", "volume after unzipping"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("nClusterLoaded", "",
                                                    "number of partial clusters preloaded from storage"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("nPageRead", "", "number of pages read from storage"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("nPageUnsealed", "", "number of pages unzipped and decoded"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("timeWallRead", "ns", "wall clock time spent reading"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("timeWallUnzip", "ns", "wall clock time spent decompressing"),
      *fMetrics.MakeCounter<RNTupleTickCounter<RNTupleAtomicCounter> *>("timeCpuRead", "ns", "CPU time spent reading"),
      *fMetrics.MakeCounter<RNTupleTickCounter<RNTupleAtomicCounter> *>("timeCpuUnzip", "ns",
                                                                        "CPU time spent decompressing"),
      *fMetrics.MakeCounter<RNTupleCalcPerf *>(
         "bwRead", "MB/s", "bandwidth compressed bytes read per second", fMetrics,
         [](const RNTupleMetrics &metrics) -> std::pair<bool, double> {
            if (const auto szReadPayload = metrics.GetLocalCounter("szReadPayload")) {
               if (const auto szReadOverhead = metrics.GetLocalCounter("szReadOverhead")) {
                  if (const auto timeWallRead = metrics.GetLocalCounter("timeWallRead")) {
                     if (auto walltime = timeWallRead->GetValueAsInt()) {
                        double payload = szReadPayload->GetValueAsInt();
                        double overhead = szReadOverhead->GetValueAsInt();
                        // unit: bytes / nanosecond = GB/s
                        return {true, (1000. * (payload + overhead) / walltime)};
                     }
                  }
               }
            }
            return {false, -1.};
         }),
      *fMetrics.MakeCounter<RNTupleCalcPerf *>(
         "bwReadUnzip", "MB/s", "bandwidth uncompressed bytes read per second", fMetrics,
         [](const RNTupleMetrics &metrics) -> std::pair<bool, double> {
            if (const auto szUnzip = metrics.GetLocalCounter("szUnzip")) {
               if (const auto timeWallRead = metrics.GetLocalCounter("timeWallRead")) {
                  if (auto walltime = timeWallRead->GetValueAsInt()) {
                     double unzip = szUnzip->GetValueAsInt();
                     // unit: bytes / nanosecond = GB/s
                     return {true, 1000. * unzip / walltime};
                  }
               }
            }
            return {false, -1.};
         }),
      *fMetrics.MakeCounter<RNTupleCalcPerf *>(
         "bwUnzip", "MB/s", "decompression bandwidth of uncompressed bytes per second", fMetrics,
         [](const RNTupleMetrics &metrics) -> std::pair<bool, double> {
            if (const auto szUnzip = metrics.GetLocalCounter("szUnzip")) {
               if (const auto timeWallUnzip = metrics.GetLocalCounter("timeWallUnzip")) {
                  if (auto walltime = timeWallUnzip->GetValueAsInt()) {
                     double unzip = szUnzip->GetValueAsInt();
                     // unit: bytes / nanosecond = GB/s
                     return {true, 1000. * unzip / walltime};
                  }
               }
            }
            return {false, -1.};
         }),
      *fMetrics.MakeCounter<RNTupleCalcPerf *>(
         "rtReadEfficiency", "", "ratio of payload over all bytes read", fMetrics,
         [](const RNTupleMetrics &metrics) -> std::pair<bool, double> {
            if (const auto szReadPayload = metrics.GetLocalCounter("szReadPayload")) {
               if (const auto szReadOverhead = metrics.GetLocalCounter("szReadOverhead")) {
                  if (auto payload = szReadPayload->GetValueAsInt()) {
                     // r/(r+o) = 1/((r+o)/r) = 1/(1 + o/r)
                     return {true, 1. / (1. + (1. * szReadOverhead->GetValueAsInt()) / payload)};
                  }
               }
            }
            return {false, -1.};
         }),
      *fMetrics.MakeCounter<RNTupleCalcPerf *>("rtCompression", "", "ratio of compressed bytes / uncompressed bytes",
                                               fMetrics, [](const RNTupleMetrics &metrics) -> std::pair<bool, double> {
                                                  if (const auto szReadPayload =
                                                         metrics.GetLocalCounter("szReadPayload")) {
                                                     if (const auto szUnzip = metrics.GetLocalCounter("szUnzip")) {
                                                        if (auto unzip = szUnzip->GetValueAsInt()) {
                                                           return {true, (1. * szReadPayload->GetValueAsInt()) / unzip};
                                                        }
                                                     }
                                                  }
                                                  return {false, -1.};
                                               })});
}

ROOT::RResult<ROOT::Internal::RPage>
ROOT::Internal::RPageSource::UnsealPage(const RSealedPage &sealedPage, const RColumnElementBase &element)
{
   return UnsealPage(sealedPage, element, fPageAllocator);
}

ROOT::RResult<ROOT::Internal::RPage> ROOT::Internal::RPageSource::UnsealPage(const RSealedPage &sealedPage,
                                                                             const RColumnElementBase &element,
                                                                             ROOT::Internal::RPageAllocator &pageAlloc)
{
   // Unsealing a page zero is a no-op.  `RPageRange::ExtendToFitColumnRange()` guarantees that the page zero buffer is
   // large enough to hold `sealedPage.fNElements`
   if (sealedPage.GetBuffer() == ROOT::Internal::RPage::GetPageZeroBuffer()) {
      auto page = pageAlloc.NewPage(element.GetSize(), sealedPage.GetNElements());
      page.GrowUnchecked(sealedPage.GetNElements());
      memset(page.GetBuffer(), 0, page.GetNBytes());
      return page;
   }

   auto rv = sealedPage.VerifyChecksumIfEnabled();
   if (!rv)
      return R__FORWARD_ERROR(rv);

   const auto bytesPacked = element.GetPackedSize(sealedPage.GetNElements());
   auto page = pageAlloc.NewPage(element.GetPackedSize(), sealedPage.GetNElements());
   if (sealedPage.GetDataSize() != bytesPacked) {
      ROOT::Internal::RNTupleDecompressor::Unzip(sealedPage.GetBuffer(), sealedPage.GetDataSize(), bytesPacked,
                                                 page.GetBuffer());
   } else {
      // We cannot simply map the sealed page as we don't know its life time. Specialized page sources
      // may decide to implement to not use UnsealPage but to custom mapping / decompression code.
      // Note that usually pages are compressed.
      memcpy(page.GetBuffer(), sealedPage.GetBuffer(), bytesPacked);
   }

   if (!element.IsMappable()) {
      auto tmp = pageAlloc.NewPage(element.GetSize(), sealedPage.GetNElements());
      element.Unpack(tmp.GetBuffer(), page.GetBuffer(), sealedPage.GetNElements());
      page = std::move(tmp);
   }

   page.GrowUnchecked(sealedPage.GetNElements());
   return page;
}

void ROOT::Internal::RPageSource::RegisterStreamerInfos()
{
   if (fHasStreamerInfosRegistered)
      return;

   for (const auto &extraTypeInfo : fDescriptor.GetExtraTypeInfoIterable()) {
      if (extraTypeInfo.GetContentId() != EExtraTypeInfoIds::kStreamerInfo)
         continue;
      // We don't need the result, it's enough that during deserialization, BuildCheck() is called for every
      // streamer info record.
      RNTupleSerializer::DeserializeStreamerInfos(extraTypeInfo.GetContent()).Unwrap();
   }

   fHasStreamerInfosRegistered = true;
}

void ROOT::Internal::RPageSource::RegisterCompressionProfiles(const ROOT::RNTupleDescriptor &desc)
{
#ifdef R__HAS_SPECTRA8
   for (const auto &col : desc.GetColumnIterable()) {
      if (const auto &ctxOpt = col.GetCompressionContext(); ctxOpt.has_value()) {
         const auto &ctx = *ctxOpt;
         if (ctx.GetAlgorithm() == ROOT::RCompressionSetting::EAlgorithm::kSpectra8 &&
             ctx.GetContextType() == ROOT::RCompressionContext::EType::kSpectra8CrystalProfile) {
            auto profileId = ctx.GetProfileId();
            if (profileId != 0 && ctx.GetSize() > 0) {
               R__Spectra8RegisterProfileModel(profileId, ctx.GetPayload().data(), ctx.GetSize());
            }
         }
      }
   }
#else
   (void)desc;
#endif
}

//------------------------------------------------------------------------------

bool ROOT::Internal::RWritePageMemoryManager::RColumnInfo::operator>(const RColumnInfo &other) const
{
   // Make the sort order unique by adding the physical on-disk column id as a secondary key
   if (fCurrentPageSize == other.fCurrentPageSize)
      return fColumn->GetOnDiskId() > other.fColumn->GetOnDiskId();
   return fCurrentPageSize > other.fCurrentPageSize;
}

bool ROOT::Internal::RWritePageMemoryManager::TryEvict(std::size_t targetAvailableSize, std::size_t pageSizeLimit)
{
   if (fMaxAllocatedBytes - fCurrentAllocatedBytes >= targetAvailableSize)
      return true;

   auto itr = fColumnsSortedByPageSize.begin();
   while (itr != fColumnsSortedByPageSize.end()) {
      if (itr->fCurrentPageSize <= pageSizeLimit)
         break;
      if (itr->fCurrentPageSize == itr->fInitialPageSize) {
         ++itr;
         continue;
      }

      // Flushing the current column will invalidate itr
      auto itrFlush = itr++;

      RColumnInfo next;
      if (itr != fColumnsSortedByPageSize.end())
         next = *itr;

      itrFlush->fColumn->Flush();
      if (fMaxAllocatedBytes - fCurrentAllocatedBytes >= targetAvailableSize)
         return true;

      if (next.fColumn == nullptr)
         return false;
      itr = fColumnsSortedByPageSize.find(next);
   };

   return false;
}

bool ROOT::Internal::RWritePageMemoryManager::TryUpdate(RWriteColumn &column, std::size_t newWritePageSize)
{
   const RColumnInfo key{&column, column.GetWritePageCapacity(), 0};
   auto itr = fColumnsSortedByPageSize.find(key);
   if (itr == fColumnsSortedByPageSize.end()) {
      if (!TryEvict(newWritePageSize, 0))
         return false;
      fColumnsSortedByPageSize.insert({&column, newWritePageSize, newWritePageSize});
      fCurrentAllocatedBytes += newWritePageSize;
      return true;
   }

   RColumnInfo elem{*itr};
   assert(newWritePageSize >= elem.fInitialPageSize);

   if (newWritePageSize == elem.fCurrentPageSize)
      return true;

   fColumnsSortedByPageSize.erase(itr);

   if (newWritePageSize < elem.fCurrentPageSize) {
      // Page got smaller
      fCurrentAllocatedBytes -= elem.fCurrentPageSize - newWritePageSize;
      elem.fCurrentPageSize = newWritePageSize;
      fColumnsSortedByPageSize.insert(elem);
      return true;
   }

   // Page got larger, we may need to make space available
   const auto diffBytes = newWritePageSize - elem.fCurrentPageSize;
   if (!TryEvict(diffBytes, elem.fCurrentPageSize)) {
      // Don't change anything, let the calling column flush itself
      // TODO(jblomer): we may consider skipping the column in TryEvict and thus avoiding erase+insert
      fColumnsSortedByPageSize.insert(elem);
      return false;
   }
   fCurrentAllocatedBytes += diffBytes;
   elem.fCurrentPageSize = newWritePageSize;
   fColumnsSortedByPageSize.insert(elem);
   return true;
}

//------------------------------------------------------------------------------

void ROOT::Internal::CallInitImplOn(RPageSink &sink, RNTupleModel &model)
{
   sink.InitImpl(model);
}

ROOT::Internal::RPageSink::RPageSink(std::string_view name, const ROOT::RNTupleWriteOptions &options)
   : fNTupleName(name), fOptions(options.Clone()), fWritePageMemoryManager(options.GetPageBufferBudget()), fMetrics("")
{
   ROOT::Internal::EnsureValidNameForRNTuple(name, "RNTuple").ThrowOnError();

#ifdef R__HAS_SPECTRA8
   if (!fOptions->GetEnableColumnEncoding()) {
      const auto algorithm = ROOT::RCompressionSetting::AlgorithmFromCompressionSettings(fOptions->GetCompression());
      if (algorithm == ROOT::RCompressionSetting::EAlgorithm::kSpectra8)
         R__SetSpectra8Filters(1);
   }
#endif
}

ROOT::Internal::RPageSink::~RPageSink() {}

#ifdef R__HAS_SPECTRA8
namespace {

/// Pretrained Crystal profile for one column layout. Stride-4 models match 32-bit
/// columns; text matches byte columns. Other layouts stay on the dynamic model.
int Spectra8ProfileForColumnType(ROOT::ENTupleColumnType type)
{
   switch (type) {
   case ROOT::ENTupleColumnType::kReal32:
      return kSpectra8ProfileFloatKinematics;
   case ROOT::ENTupleColumnType::kIndex32:
   case ROOT::ENTupleColumnType::kUInt32:
      return kSpectra8ProfilePoissonCounts;
   case ROOT::ENTupleColumnType::kChar:
      return kSpectra8ProfileText;
   default:
      return kSpectra8ProfileNone;
   }
}

/// Stride in bytes for empirical profile training based on column layout.
unsigned DetermineStrideForColumnType(ROOT::ENTupleColumnType type)
{
   switch (type) {
   case ROOT::ENTupleColumnType::kReal32:
   case ROOT::ENTupleColumnType::kIndex32:
   case ROOT::ENTupleColumnType::kUInt32:
   case ROOT::ENTupleColumnType::kInt32:
   case ROOT::ENTupleColumnType::kSplitInt32:
   case ROOT::ENTupleColumnType::kSplitUInt32:
   case ROOT::ENTupleColumnType::kSplitReal32:
   case ROOT::ENTupleColumnType::kSplitIndex32:
      return 4;
   case ROOT::ENTupleColumnType::kReal64:
   case ROOT::ENTupleColumnType::kIndex64:
   case ROOT::ENTupleColumnType::kUInt64:
   case ROOT::ENTupleColumnType::kInt64:
   case ROOT::ENTupleColumnType::kSplitInt64:
   case ROOT::ENTupleColumnType::kSplitUInt64:
   case ROOT::ENTupleColumnType::kSplitReal64:
   case ROOT::ENTupleColumnType::kSplitIndex64:
      return 8;
   case ROOT::ENTupleColumnType::kInt16:
   case ROOT::ENTupleColumnType::kUInt16:
   case ROOT::ENTupleColumnType::kReal16:
   case ROOT::ENTupleColumnType::kSplitInt16:
   case ROOT::ENTupleColumnType::kSplitUInt16:
      return 2;
   case ROOT::ENTupleColumnType::kByte:
   case ROOT::ENTupleColumnType::kChar:
   case ROOT::ENTupleColumnType::kInt8:
   case ROOT::ENTupleColumnType::kUInt8:
   case ROOT::ENTupleColumnType::kBit:
      return 1;
   default:
      return 0;
   }
}

/// Sets the zip profile for this thread and restores it when the page seal returns.
struct Spectra8CallProfileGuard {
   int fPrevious{-1};
   unsigned fPreviousId{0};
   bool fActive{false};
   explicit Spectra8CallProfileGuard(int profile, unsigned profileId = 0)
   {
      if (profile < 0 && profileId == 0)
         return;
      fPrevious = R__GetSpectra8CallProfile();
      fPreviousId = R__GetSpectra8CallProfileId();
      if (profileId != 0) {
         R__SetSpectra8CallProfile(kSpectra8ProfileCustom);
         R__SetSpectra8CallProfileId(profileId);
      } else {
         R__SetSpectra8CallProfile(profile);
         R__SetSpectra8CallProfileId(0);
      }
      fActive = true;
   }
   ~Spectra8CallProfileGuard()
   {
      if (fActive) {
         R__SetSpectra8CallProfile(fPrevious);
         R__SetSpectra8CallProfileId(fPreviousId);
      }
   }
   Spectra8CallProfileGuard(const Spectra8CallProfileGuard &) = delete;
   Spectra8CallProfileGuard &operator=(const Spectra8CallProfileGuard &) = delete;
};

/// Selects the trained OpenZL compressor for the zip calls of this thread and restores the previous one when the
/// page seal returns. Inactive for id 0.
struct Spectra8CallOpenZlModelGuard {
   unsigned fPrevious{0};
   bool fActive{false};
   explicit Spectra8CallOpenZlModelGuard(unsigned modelId)
   {
      if (modelId == 0)
         return;
      fPrevious = R__GetSpectra8CallOpenZlModel();
      R__SetSpectra8CallOpenZlModel(modelId);
      fActive = true;
   }
   ~Spectra8CallOpenZlModelGuard()
   {
      if (fActive)
         R__SetSpectra8CallOpenZlModel(fPrevious);
   }
   Spectra8CallOpenZlModelGuard(const Spectra8CallOpenZlModelGuard &) = delete;
   Spectra8CallOpenZlModelGuard &operator=(const Spectra8CallOpenZlModelGuard &) = delete;
};

/// True if the Spectra8 zip calls of this thread go to the OpenZL codec.
bool Spectra8UsesOpenZl()
{
   const int callCodec = R__GetSpectra8CallCodec();
   return (callCodec >= 0 ? callCodec : R__GetSpectra8Codec()) == kSpectra8CodecOpenZl;
}

/// Column profile for the profile flavour. Standard Crystal leaves this inactive so
/// byte filters and the dynamic model stay in use.
int Spectra8CallProfileForPage(const ROOT::Internal::RColumnElementBase &element, std::uint32_t compressionSettings)
{
   if (!R__GetSpectra8ProfilePerColumn() || R__GetSpectra8Codec() != kSpectra8CodecCrystal ||
       R__GetSpectra8Profile() != kSpectra8ProfileNone)
      return -1;
   const auto algorithm = ROOT::RCompressionSetting::AlgorithmFromCompressionSettings(compressionSettings);
   if (algorithm != ROOT::RCompressionSetting::EAlgorithm::kSpectra8)
      return -1;
   return Spectra8ProfileForColumnType(element.GetIdentifier().fOnDiskType);
}

} // namespace
#endif

ROOT::Internal::RSealedPage ROOT::Internal::RPageSink::SealPage(const RSealPageConfig &config)
{
   assert(config.fPage);
   assert(config.fElement);
   assert(config.fBuffer);

   unsigned char *pageBuf = reinterpret_cast<unsigned char *>(config.fPage->GetBuffer());
   bool isAdoptedBuffer = true;
   auto nBytesPacked = config.fPage->GetNBytes();
   auto nBytesChecksum = config.fWriteChecksum * RSealedPage::kNBytesPageChecksum;

   if (!config.fElement->IsMappable()) {
      nBytesPacked = config.fElement->GetPackedSize(config.fPage->GetNElements());
      pageBuf = new unsigned char[nBytesPacked];
      isAdoptedBuffer = false;
      config.fElement->Pack(pageBuf, config.fPage->GetBuffer(), config.fPage->GetNElements());
   }
   auto nBytesZipped = nBytesPacked;

#ifdef R__HAS_SPECTRA8
   unsigned profileId = config.fCompressionProfileId;
   // With the OpenZL codec, the id names the column's trained compressor and not a Crystal profile.
   const unsigned openZlModelId = Spectra8UsesOpenZl() ? profileId : 0;
   if (openZlModelId != 0)
      profileId = 0;
   int stdProfile = profileId ? kSpectra8ProfileCustom : Spectra8CallProfileForPage(*config.fElement, config.fCompressionSettings);
   Spectra8CallProfileGuard columnProfile(stdProfile, profileId);
   Spectra8CallOpenZlModelGuard columnOpenZlModel(openZlModelId);
#endif
   if ((config.fCompressionSettings != 0) || !config.fElement->IsMappable() || !config.fAllowAlias ||
       config.fWriteChecksum) {
      nBytesZipped =
         ROOT::Internal::RNTupleCompressor::Zip(pageBuf, nBytesPacked, config.fCompressionSettings, config.fBuffer);
      if (!isAdoptedBuffer)
         delete[] pageBuf;
      pageBuf = reinterpret_cast<unsigned char *>(config.fBuffer);
      isAdoptedBuffer = true;
   }

   R__ASSERT(isAdoptedBuffer);

   RSealedPage sealedPage{pageBuf, nBytesZipped + nBytesChecksum, config.fPage->GetNElements(), config.fWriteChecksum};
   sealedPage.ChecksumIfEnabled();

   return sealedPage;
}

ROOT::Internal::RSealedPage
ROOT::Internal::RPageSink::SealPage(const ROOT::Internal::RPage &page, const RColumnElementBase &element,
                                    std::uint32_t profileId)
{
   const auto nBytes = page.GetNBytes() + GetWriteOptions().GetEnablePageChecksums() * RSealedPage::kNBytesPageChecksum;
   if (fSealPageBuffer.size() < nBytes)
      fSealPageBuffer.resize(nBytes);

   RSealPageConfig config;
   config.fPage = &page;
   config.fElement = &element;
   config.fCompressionSettings = GetWriteOptions().GetCompression();
   config.fCompressionProfileId = profileId;
   config.fWriteChecksum = GetWriteOptions().GetEnablePageChecksums();
   config.fAllowAlias = true;
   config.fBuffer = fSealPageBuffer.data();

   return SealPage(config);
}

void ROOT::Internal::RPageSink::Init(RNTupleModel &model)
{
   InitImpl(model);

   ROOT::Internal::RNTupleModelChangeset initialChangeset{model};

   auto &fieldZero = ROOT::Internal::GetFieldZeroOfModel(model);
   initialChangeset.fAddedFields.reserve(fieldZero.GetMutableSubfields().size());
   for (auto f : fieldZero.GetMutableSubfields())
      initialChangeset.fAddedFields.emplace_back(f);

   auto &projectedFields = ROOT::Internal::GetProjectedFieldsOfModel(model);
   projectedFields.GetFieldZero().SetOnDiskId(0);
   initialChangeset.fAddedProjectedFields.reserve(projectedFields.GetFieldZero().GetMutableSubfields().size());
   for (auto f : projectedFields.GetFieldZero().GetMutableSubfields())
      initialChangeset.fAddedProjectedFields.emplace_back(f);

   UpdateSchema(initialChangeset, 0U);

   CommitHeader();
}

void ROOT::Internal::RPageSink::UpdateSchema(const ROOT::Internal::RNTupleModelChangeset &changeset,
                                             ROOT::NTupleSize_t firstEntry)
{
   if (fIsInitialized) {
      for (const auto &field : changeset.fAddedFields) {
         if (field->GetStructure() == ENTupleStructure::kStreamer) {
            throw ROOT::RException(R__FAIL("a Model cannot be extended with Streamer fields"));
         }
      }
   }
   R__ASSERT(firstEntry >= GetNCommittedEntries());

   BeginSchemaUpdate(changeset);

   for (auto f : changeset.fAddedFields) {
      // ConnectPageSink issues in turn calls to `NewColumn()/CommitColumn()`
      ROOT::Internal::CallConnectPageSinkOnField(*f, *this, firstEntry);
      for (auto &descendant : *f)
         ROOT::Internal::CallConnectPageSinkOnField(descendant, *this, firstEntry);
   }

   auto addProjectedField = [&](ROOT::RFieldBase &f) {
      auto fieldBuilder = NewField();
      f.SetOnDiskId(fieldBuilder.GetFieldId());
      FillDescriptorFromField(f, fieldBuilder);

      const auto sourceFieldId =
         ROOT::Internal::GetProjectedFieldsOfModel(changeset.fModel).GetSourceField(&f)->GetOnDiskId();

      CommitProjectedField(sourceFieldId, fieldBuilder.MoveDescriptor().Unwrap());
   };
   for (auto f : changeset.fAddedProjectedFields) {
      addProjectedField(*f);
      for (auto &descendant : *f)
         addProjectedField(descendant);
   }

   CommitSchemaUpdate(changeset);

   fIsInitialized = true;
}

ROOT::Internal::RNTupleLink ROOT::Internal::RPageSink::CommitDataset()
{
   for (const auto &cb : fOnDatasetCommitCallbacks)
      cb(*this);
   return CommitDatasetImpl();
}

ROOT::Internal::RPage ROOT::Internal::RPageSink::ReservePage(RWriteColumn &column, std::size_t nElements)
{
   R__ASSERT(nElements > 0);
   const auto elementSize = column.GetElement()->GetSize();
   const auto nBytes = elementSize * nElements;
   if (!fWritePageMemoryManager.TryUpdate(column, nBytes))
      return ROOT::Internal::RPage();
   return fPageAllocator.NewPage(elementSize, nElements);
}

//------------------------------------------------------------------------------

std::unique_ptr<ROOT::Internal::RPageSink>
ROOT::Internal::RPagePersistentSink::Create(std::string_view ntupleName, std::string_view location,
                                            const ROOT::RNTupleWriteOptions &options)
{
   if (ntupleName.empty()) {
      throw RException(R__FAIL("empty RNTuple name"));
   }
   if (location.empty()) {
      throw RException(R__FAIL("empty storage location"));
   }
   if (location.find("daos://") == 0) {
#ifdef R__ENABLE_DAOS
      return std::make_unique<ROOT::Experimental::Internal::RPageSinkDaos>(ntupleName, location, options);
#else
      throw RException(R__FAIL("This RNTuple build does not support DAOS."));
#endif
   }

   if (ROOT::StartsWith(location, "ntpl+s3+http://") || ROOT::StartsWith(location, "ntpl+s3+https://")) {
#ifdef R__ENABLE_S3
      return std::make_unique<ROOT::Experimental::Internal::RPageSinkS3>(ntupleName, location, options);
#else
      throw RException(R__FAIL("This RNTuple build does not support S3. Rebuild ROOT with the 'curl' "
                               "cmake option enabled (-Dcurl=ON) to enable the S3 backend."));
#endif
   }

   // Otherwise assume that the user wants us to create a file.
   return std::make_unique<ROOT::Internal::RPageSinkFile>(ntupleName, location, options);
}

ROOT::Internal::RPagePersistentSink::RPagePersistentSink(std::string_view name,
                                                         const ROOT::RNTupleWriteOptions &options)
   : RPageSink(name, options)
{
}

ROOT::Internal::RPagePersistentSink::~RPagePersistentSink() {}

void ROOT::Internal::RPagePersistentSink::BeginSchemaUpdate(const ROOT::Internal::RNTupleModelChangeset &changeset)
{
   assert(fNPhysicalColumnsInSchemaUpdate == 0);

   const auto &descriptor = fDescriptorBuilder.GetDescriptor();

   if (descriptor.GetNLogicalColumns() > descriptor.GetNPhysicalColumns()) {
      // If we already have alias columns, add an offset to the alias columns so that the new physical columns
      // of the changeset follow immediately the already existing physical columns
      auto getNColumns = [](const ROOT::RFieldBase &f) -> std::size_t {
         const auto &reps = f.GetColumnRepresentatives();
         if (reps.empty())
            return 0;
         return reps.size() * reps[0].size();
      };
      std::uint32_t nNewPhysicalColumns = 0;
      for (auto f : changeset.fAddedFields) {
         nNewPhysicalColumns += getNColumns(*f);
         for (const auto &descendant : *f)
            nNewPhysicalColumns += getNColumns(descendant);
      }
      fDescriptorBuilder.ShiftAliasColumns(nNewPhysicalColumns);
   }
}

ROOT::Internal::RFieldDescriptorBuilder ROOT::Internal::RPagePersistentSink::NewField()
{
   RFieldDescriptorBuilder fieldBuilder(fDescriptorBuilder.GetStringPool());
   fieldBuilder.FieldId(fDescriptorBuilder.GetDescriptor().GetNFields());
   return fieldBuilder;
}

void ROOT::Internal::RPagePersistentSink::CommitField(RFieldDescriptor fieldDesc)
{
   const auto fieldId = fieldDesc.GetId();
   const auto parentId = fieldDesc.GetParentId();
   fDescriptorBuilder.AddField(std::move(fieldDesc));
   fDescriptorBuilder.AddFieldLink(parentId, fieldId);
}

void ROOT::Internal::RPagePersistentSink::CommitProjectedField(DescriptorId_t sourceFieldId, RFieldDescriptor fieldDesc)
{
   const auto fieldId = fieldDesc.GetId();
   const auto parentId = fieldDesc.GetParentId();

   fDescriptorBuilder.AddField(std::move(fieldDesc));
   fDescriptorBuilder.AddFieldLink(parentId, fieldId);
   fDescriptorBuilder.AddFieldProjection(sourceFieldId, fieldId);

   const auto &desc = fDescriptorBuilder.GetDescriptor();
   for (const auto &source : desc.GetColumnIterable(sourceFieldId)) {
      const auto targetId = desc.GetNLogicalColumns();
      RColumnDescriptorBuilder columnBuilder;
      columnBuilder.LogicalColumnId(targetId)
         .PhysicalColumnId(source.GetLogicalId())
         .FieldId(fieldId)
         .BitsOnStorage(source.GetBitsOnStorage())
         .ValueRange(source.GetValueRange())
         .Type(source.GetType())
         .Index(source.GetIndex())
         .RepresentationIndex(source.GetRepresentationIndex());
      fDescriptorBuilder.AddColumn(columnBuilder.MoveDescriptor().Unwrap());
   }
}

ROOT::Internal::RColumnDescriptorBuilder ROOT::Internal::RPagePersistentSink::NewColumn()
{
   const auto columnId = fDescriptorBuilder.GetDescriptor().GetNPhysicalColumns();
   RColumnDescriptorBuilder columnBuilder;
   columnBuilder.LogicalColumnId(columnId).PhysicalColumnId(columnId);
   return columnBuilder;
}

void ROOT::Internal::RPagePersistentSink::CommitColumn(RColumnDescriptor columnDesc)
{
   fDescriptorBuilder.AddColumn(std::move(columnDesc));
   fNPhysicalColumnsInSchemaUpdate++;
}

void ROOT::Internal::RPagePersistentSink::CommitSchemaUpdate(const ROOT::Internal::RNTupleModelChangeset &)
{
   const auto &descriptor = fDescriptorBuilder.GetDescriptor();

   const auto nColumns = descriptor.GetNPhysicalColumns();
   fOpenColumnRanges.reserve(fOpenColumnRanges.size() + fNPhysicalColumnsInSchemaUpdate);
   fOpenPageRanges.reserve(fOpenPageRanges.size() + fNPhysicalColumnsInSchemaUpdate);
   for (ROOT::DescriptorId_t i = nColumns - fNPhysicalColumnsInSchemaUpdate; i < nColumns; ++i) {
      ROOT::RClusterDescriptor::RColumnRange columnRange;
      columnRange.SetPhysicalColumnId(i);
      // We set the first element index in the current cluster to the first element that is part of a materialized page
      // (i.e., that is part of a page list). For columns created during late model extension, however, the column range
      // is fixed up as needed by `RClusterDescriptorBuilder::AddExtendedColumnRanges()` on read back.
      columnRange.SetFirstElementIndex(descriptor.GetColumnDescriptor(i).GetFirstElementIndex());
      columnRange.SetNElements(0);
      columnRange.SetCompressionSettings(GetWriteOptions().GetCompression());
      fOpenColumnRanges.emplace_back(columnRange);
      ROOT::RClusterDescriptor::RPageRange pageRange;
      pageRange.SetPhysicalColumnId(i);
      fOpenPageRanges.emplace_back(std::move(pageRange));
   }

   // Mapping of memory to on-disk column IDs usually happens during serialization of the ntuple header. If the
   // header was already serialized, this has to be done manually as it is required for page list serialization.
   if (fSerializationContext.GetHeaderSize() > 0)
      fSerializationContext.MapSchema(descriptor, /*forHeaderExtension=*/true);

   fNPhysicalColumnsInSchemaUpdate = 0;
}

void ROOT::Internal::RPagePersistentSink::UpdateExtraTypeInfo(const ROOT::RExtraTypeInfoDescriptor &extraTypeInfo)
{
   if (extraTypeInfo.GetContentId() != EExtraTypeInfoIds::kStreamerInfo)
      throw RException(R__FAIL("ROOT bug: unexpected type extra info in UpdateExtraTypeInfo()"));

   fInfosOfStreamerFields.merge(RNTupleSerializer::DeserializeStreamerInfos(extraTypeInfo.GetContent()).Unwrap());
}

void ROOT::Internal::RPagePersistentSink::InitImpl(ROOT::RNTupleModel &model)
{
   fDescriptorBuilder.SetNTuple(GetNTupleName(), model.GetDescription());
   fDescriptorBuilder.SetVersionForWriting();

   auto &fieldZero = ROOT::Internal::GetFieldZeroOfModel(model);
   fieldZero.SetOnDiskId(0);
   fDescriptorBuilder.AddField(fieldZero, 0);
   ROOT::Internal::GetProjectedFieldsOfModel(model).GetFieldZero().SetOnDiskId(0);
}

void ROOT::Internal::RPagePersistentSink::CommitHeader()
{
   // The models of learned profiles are serialized with the header, which is then written with the first cluster
   if (!GetWriteOptions().GetEnableLearnedProfiles())
      EnsureHeaderCommitted();
}

void ROOT::Internal::RPagePersistentSink::EnsureHeaderCommitted()
{
   if (fHeaderCommitted)
      return;

   // Last chance for learned profiles: their models go into the header's column records.
   TrainPendingColumnProfiles();

   const auto &descriptor = fDescriptorBuilder.GetDescriptor();
   fSerializationContext = RNTupleSerializer::SerializeHeader(nullptr, descriptor).Unwrap();
   auto buffer = MakeUninitArray<unsigned char>(fSerializationContext.GetHeaderSize());
   fSerializationContext = RNTupleSerializer::SerializeHeader(buffer.get(), descriptor).Unwrap();
   CommitHeaderImpl(buffer.get(), fSerializationContext.GetHeaderSize());

   fHeaderCommitted = true;
   fDescriptorBuilder.BeginHeaderExtension();
}

std::unique_ptr<ROOT::RNTupleModel>
ROOT::Internal::RPagePersistentSink::InitFromDescriptor(const ROOT::RNTupleDescriptor &srcDescriptor, bool copyClusters,
                                                        bool dropColumnEncoding)
{
   // Create new descriptor
   fDescriptorBuilder.SetSchemaFromExisting(srcDescriptor);
   if (dropColumnEncoding)
      fDescriptorBuilder.DemoteSplitColumnTypes();
   // This is needed to be able to use GetTypeNameForComparison()
   fDescriptorBuilder.SetVersionForWriting();
   const auto &descriptor = fDescriptorBuilder.GetDescriptor();

   // Create column/page ranges
   const auto nColumns = descriptor.GetNPhysicalColumns();
   R__ASSERT(fOpenColumnRanges.empty() && fOpenPageRanges.empty());
   fOpenColumnRanges.reserve(nColumns);
   fOpenPageRanges.reserve(nColumns);
   for (ROOT::DescriptorId_t i = 0; i < nColumns; ++i) {
      const auto &column = descriptor.GetColumnDescriptor(i);
      ROOT::RClusterDescriptor::RColumnRange columnRange;
      columnRange.SetPhysicalColumnId(i);
      columnRange.SetFirstElementIndex(column.GetFirstElementIndex());
      columnRange.SetNElements(0);
      columnRange.SetCompressionSettings(GetWriteOptions().GetCompression());
      fOpenColumnRanges.emplace_back(columnRange);
      ROOT::RClusterDescriptor::RPageRange pageRange;
      pageRange.SetPhysicalColumnId(i);
      fOpenPageRanges.emplace_back(std::move(pageRange));
   }

   if (copyClusters) {
      // Clone and add all cluster descriptors
      R__ASSERT(srcDescriptor.GetNClusters() == srcDescriptor.GetNActiveClusters());
      for (const auto &cluster : srcDescriptor.GetActiveClusterIterable()) {
         auto nEntries = cluster.GetNEntries();
         for (unsigned int i = 0; i < fOpenColumnRanges.size(); ++i) {
            R__ASSERT(fOpenColumnRanges[i].GetPhysicalColumnId() == i);
            if (!cluster.ContainsColumn(i)) // a cluster may not contain a column if that column is deferred
               break;
            const auto &columnRange = cluster.GetColumnRange(i);
            R__ASSERT(columnRange.GetPhysicalColumnId() == i);
            // TODO: properly handle suppressed columns (check MarkSuppressedColumnRange())
            fOpenColumnRanges[i].IncrementFirstElementIndex(columnRange.GetNElements());
         }
         fDescriptorBuilder.AddCluster(cluster.Clone());
         fPrevClusterNEntries += nEntries;
      }
   }

   // Recode-without-model skips C++ field reconstruction (streamer fields would otherwise need dictionaries).
   std::unique_ptr<ROOT::RNTupleModel> model;
   if (!dropColumnEncoding) {
      auto modelOpts = ROOT::RNTupleDescriptor::RCreateModelOptions();
      modelOpts.SetReconstructProjections(true);
      // We want to emulate unknown types to allow merging RNTuples containing types that we lack dictionaries for.
      modelOpts.SetEmulateUnknownTypes(true);
      model = descriptor.CreateModel(modelOpts);
      if (!copyClusters) {
         auto &projectedFields = ROOT::Internal::GetProjectedFieldsOfModel(*model);
         projectedFields.GetFieldZero().SetOnDiskId(model->GetConstFieldZero().GetOnDiskId());
      }
   }

   // The models of learned profiles are serialized with the header. If this sink can train them (see
   // EnsureColumnProfile()), the header is committed with the first cluster, as in CommitHeader(). Copied clusters
   // are the exception: their page list can be committed before any new cluster, and it needs the header's
   // serialization context.
   bool trainsProfiles = GetWriteOptions().GetEnableLearnedProfiles();
#ifdef R__HAS_SPECTRA8
   trainsProfiles = trainsProfiles || (R__GetSpectra8Profile() == kSpectra8ProfileCustom);
#endif
   if (!trainsProfiles || copyClusters)
      EnsureHeaderCommitted();

   // mark this sink as initialized
   fIsInitialized = true;

   return model;
}

ROOT::DescriptorId_t
ROOT::Internal::RPagePersistentSink::AddColumnRepresentation(const ROOT::RFieldDescriptor &field,
                                                             std::span<const RColumnFormat> newRepresentation,
                                                             std::uint64_t clusterOffset)
{
   const auto &descriptor = fDescriptorBuilder.GetDescriptor();

   assert(&descriptor.GetFieldDescriptor(field.GetId()) == &field);
   assert(!field.IsProjectedField());
   assert(field.GetColumnCardinality() > 0);
   assert(!field.GetLogicalColumnIds().empty());
   assert(newRepresentation.size() == field.GetColumnCardinality());

   const std::size_t firstPhysicalIndex = fDescriptorBuilder.GetDescriptor().GetNPhysicalColumns();
   const std::uint16_t reprIndex = field.GetLogicalColumnIds().size() / field.GetColumnCardinality();

   fDescriptorBuilder.ShiftAliasColumns(newRepresentation.size());

   std::uint16_t columnIndex = 0; // index into the representation
   for (auto columnRepr : newRepresentation) {
      std::size_t bitsOnStorage = columnRepr.fBitWidth;
      if (!bitsOnStorage) {
         const auto [rangeMin, rangeMax] = ROOT::Internal::RColumnElementBase::GetValidBitRange(columnRepr.fType);
         if (rangeMin != rangeMax) {
            throw ROOT::RException(R__FAIL("bit width must be given for columns of variable bit width"));
         }
         bitsOnStorage = rangeMin;
      }

      const ROOT::DescriptorId_t firstReprColumnId = field.GetLogicalColumnIds()[columnIndex];
      const auto &firstReprColumnRange = fOpenColumnRanges.at(firstReprColumnId);
      const ROOT::DescriptorId_t columnId = firstPhysicalIndex + columnIndex;
      // NOTE: this is always non-negative because it's the sum of two unsigned integers.
      const std::uint64_t newReprFirstElemIndex = firstReprColumnRange.GetFirstElementIndex() + clusterOffset;

      RColumnDescriptorBuilder columnBuilder;
      columnBuilder.LogicalColumnId(columnId)
         .PhysicalColumnId(columnId)
         .FieldId(field.GetId())
         .BitsOnStorage(bitsOnStorage)
         .Type(columnRepr.fType)
         .Index(columnIndex)
         .FirstElementIndex(newReprFirstElemIndex)
         .RepresentationIndex(reprIndex)
         .ValueRange(columnRepr.fValueRange);
      if (newReprFirstElemIndex)
         columnBuilder.SetSuppressedDeferred();
      fDescriptorBuilder.AddColumn(columnBuilder.MoveDescriptor().Unwrap());

      if (newReprFirstElemIndex != 0) {
         for (auto parentId = field.GetParentId(); parentId != ROOT::kInvalidDescriptorId;) {
            const ROOT::RFieldDescriptor &parent = descriptor.GetFieldDescriptor(parentId);
            if (parent.GetStructure() == ROOT::ENTupleStructure::kCollection ||
                parent.GetStructure() == ROOT::ENTupleStructure::kVariant) {
               fDescriptorBuilder.SetFeature(RNTupleDescriptor::kFeatureFlag_NestedDeferredColumns);
               break;
            }
            parentId = parent.GetParentId();
         }
      }

      ROOT::RClusterDescriptor::RColumnRange columnRange;
      columnRange.SetPhysicalColumnId(columnId);
      columnRange.SetFirstElementIndex(firstReprColumnRange.GetFirstElementIndex());
      columnRange.SetNElements(0);
      columnRange.SetCompressionSettings(GetWriteOptions().GetCompression());
      fOpenColumnRanges.emplace_back(columnRange);

      ROOT::RClusterDescriptor::RPageRange pageRange;
      pageRange.SetPhysicalColumnId(columnId);
      fOpenPageRanges.emplace_back(std::move(pageRange));

      fSerializationContext.MapPhysicalColumnId(columnId);

      ++columnIndex;
   }

   fDescriptorBuilder.EnsureValidDescriptor().ThrowOnError();

   return firstPhysicalIndex;
}

void ROOT::Internal::RPagePersistentSink::AddAliasColumn(const ROOT::RNTupleDescriptor &desc,
                                                         const ROOT::RFieldDescriptor &field,
                                                         ROOT::DescriptorId_t physicalId)
{
   const auto &pointedColumn = desc.GetColumnDescriptor(physicalId);
   assert(!pointedColumn.IsAliasColumn());
   assert(field.IsProjectedField());

   const auto columnId = fDescriptorBuilder.GetDescriptor().GetNLogicalColumns();
   RColumnDescriptorBuilder columnBuilder;
   columnBuilder.LogicalColumnId(columnId)
      .PhysicalColumnId(physicalId)
      .FieldId(field.GetId())
      .Type(pointedColumn.GetType())
      .Index(pointedColumn.GetIndex())
      .BitsOnStorage(pointedColumn.GetBitsOnStorage())
      .ValueRange(pointedColumn.GetValueRange())
      .FirstElementIndex(pointedColumn.GetFirstElementIndex())
      .RepresentationIndex(pointedColumn.GetRepresentationIndex());
   fDescriptorBuilder.AddColumn(columnBuilder.MoveDescriptor().Unwrap());

   fDescriptorBuilder.EnsureValidDescriptor().ThrowOnError();
}

void ROOT::Internal::RPagePersistentSink::CommitSuppressedColumn(DescriptorId_t physicalColumnId)
{
   fOpenColumnRanges.at(physicalColumnId).SetIsSuppressed(true);
}

void ROOT::Internal::RPagePersistentSink::CommitPage(DescriptorId_t physicalColumnId, const RColumnElementBase &elem,
                                                     const ROOT::Internal::RPage &page)
{
   fOpenColumnRanges.at(physicalColumnId).IncrementNElements(page.GetNElements());

   std::uint32_t profileId = EnsureColumnProfile(physicalColumnId, page, elem);

   RSealedPage sealedPage;
   {
      RNTupleAtomicTimer timer(fCounters->fTimeWallZip, fCounters->fTimeCpuZip);
      sealedPage = SealPage(page, elem, profileId);
   }
   fCounters->fSzZip.Add(page.GetNBytes());

   ROOT::RClusterDescriptor::RPageInfo pageInfo;
   pageInfo.SetNElements(page.GetNElements());
   pageInfo.SetLocator(CommitSealedPageImpl(physicalColumnId, sealedPage));
   pageInfo.SetHasChecksum(GetWriteOptions().GetEnablePageChecksums());
   fOpenPageRanges.at(physicalColumnId).GetPageInfos().emplace_back(pageInfo);
}

std::uint32_t ROOT::Internal::RPagePersistentSink::EnsureColumnProfile(
   ROOT::DescriptorId_t physicalColumnId, const ROOT::Internal::RPage &page,
   const ROOT::Internal::RColumnElementBase &element)
{
   std::lock_guard<std::mutex> lock(*fProfileMutex);
   std::uint32_t profileId = GetColumnProfileId(physicalColumnId);
#ifdef R__HAS_SPECTRA8
   const bool useOpenZl = Spectra8UsesOpenZl();
   if (useOpenZl) {
      // A trained OpenZL compressor is needed by the writer only, so it is not tied to the header: the column is
      // trained whenever its sample is complete. A Crystal profile in the descriptor does not apply to this codec.
      profileId = 0;
      if (auto it = fOpenZlModelIds.find(physicalColumnId); it != fOpenZlModelIds.end())
         return it->second;
      // The compressor is trained on the bytes of the in-memory page and codes them as little-endian numbers, so
      // it is used only where the page is compressed as is. Packed columns stay on the generic graph.
      if (!GetWriteOptions().GetEnableLearnedProfiles() || !element.IsMappable())
         return 0;
   } else {
      if (profileId != 0)
         return profileId;
      // The column compression contexts are serialized with the header, which is committed with the first cluster
      // (TrainPendingColumnProfiles runs just before). A profile trained later would be known to this writer only,
      // so columns without a profile by then stay on the per-page model.
      if (fHeaderCommitted)
         return 0;
      if (!(GetWriteOptions().GetEnableLearnedProfiles() || R__GetSpectra8Profile() == kSpectra8ProfileCustom))
         return 0;
   }
   const auto algo = ROOT::RCompressionSetting::AlgorithmFromCompressionSettings(GetWriteOptions().GetCompression());
   if (algo != ROOT::RCompressionSetting::EAlgorithm::kSpectra8)
      return 0;
   const auto stride = DetermineStrideForColumnType(element.GetIdentifier().fOnDiskType);
   if (stride <= 0)
      return 0;

   // The profile is trained once per column on a sample of the column's uncompressed bytes. Pages committed
   // before the sample is complete are written with the per-page (dynamic) Crystal model, so the profile is
   // trained on real data instead of the small first page of the column.
   const std::size_t minSample = static_cast<std::size_t>(stride) * 16;
   const std::size_t target = std::max(GetWriteOptions().GetLearnedProfileSampleSize(), minSample);
   // Memory held by partial samples across all columns; above this, columns train on the sample they have.
   constexpr std::size_t kSampleBudget = 64 * 1024 * 1024;

   const auto *pageBytes = static_cast<const unsigned char *>(page.GetBuffer());
   const unsigned char *sample = pageBytes;
   std::size_t sampleSize = page.GetNBytes();
   auto itSample = fProfileSamples.find(physicalColumnId);
   const bool haveBuffered = (itSample != fProfileSamples.end()) && !itSample->second.empty();
   if (haveBuffered || sampleSize < target) {
      auto &buf = fProfileSamples[physicalColumnId];
      const std::size_t take = std::min(page.GetNBytes(), target - std::min(target, buf.size()));
      buf.insert(buf.end(), pageBytes, pageBytes + take);
      fProfileSampleBytes += take;
      const bool complete = buf.size() >= target;
      const bool forced = (fProfileSampleBytes >= kSampleBudget) && (buf.size() >= minSample);
      if (!complete && !forced)
         return 0;
      sample = buf.data();
      sampleSize = buf.size();
   }
   if (sampleSize < minSample)
      return 0;

   if (useOpenZl)
      profileId = TrainColumnOpenZlModel(physicalColumnId, sample, sampleSize, stride);
   else
      profileId = TrainColumnProfile(physicalColumnId, sample, sampleSize, stride);
   if (auto it = fProfileSamples.find(physicalColumnId); it != fProfileSamples.end()) {
      fProfileSampleBytes -= std::min(fProfileSampleBytes, it->second.size());
      fProfileSamples.erase(it);
   }
#endif
   return profileId;
}

std::uint32_t ROOT::Internal::RPagePersistentSink::TrainColumnProfile(ROOT::DescriptorId_t physicalColumnId,
                                                                      const unsigned char *sample,
                                                                      std::size_t sampleSize, int stride)
{
#ifdef R__HAS_SPECTRA8
   // The lane search level is decoupled from the write level: the profile is trained once per column and reused
   // for every page, so a deeper search than the per-page encode is affordable. The write level is the floor.
   const int trainLevel =
      std::max(GetWriteOptions().GetLearnedProfileTrainLevel(), static_cast<int>(GetWriteOptions().GetCompression() % 100));
   std::vector<unsigned char> modelBytes(64 * 1024);
   std::size_t modelSize = modelBytes.size();
   bool trained = R__Spectra8TrainProfileModelLevel(sample, sampleSize, stride, trainLevel, modelBytes.data(), &modelSize);
   if (!trained) {
      // The initial buffer may have been too small for the model
      modelSize = 0;
      if (R__Spectra8TrainProfileModelLevel(sample, sampleSize, stride, trainLevel, nullptr, &modelSize) &&
          modelSize > modelBytes.size()) {
         modelBytes.resize(modelSize);
         trained = R__Spectra8TrainProfileModelLevel(sample, sampleSize, stride, trainLevel, modelBytes.data(), &modelSize);
      }
   }
   if (!trained || modelSize == 0)
      return 0;
   modelBytes.resize(modelSize);
   ROOT::RCompressionContext ctx(ROOT::RCompressionSetting::EAlgorithm::kSpectra8,
                                 ROOT::RCompressionContext::EType::kSpectra8CrystalProfile, std::move(modelBytes));
   const std::uint32_t profileId = ctx.GetProfileId();
   R__Spectra8RegisterProfileModel(profileId, ctx.GetPayload().data(), ctx.GetSize());
   fDescriptorBuilder.SetFeature(ROOT::RNTupleDescriptor::kFeatureFlag_CompressionContext);
   fDescriptorBuilder.SetColumnCompressionContext(physicalColumnId, std::move(ctx));
   return profileId;
#else
   (void)physicalColumnId;
   (void)sample;
   (void)sampleSize;
   (void)stride;
   return 0;
#endif
}

std::uint32_t ROOT::Internal::RPagePersistentSink::TrainColumnOpenZlModel(ROOT::DescriptorId_t physicalColumnId,
                                                                          const unsigned char *sample,
                                                                          std::size_t sampleSize, int width)
{
   std::uint32_t modelId = 0;
#ifdef R__HAS_SPECTRA8
   // The registry of trained compressors is process-wide and its ids are never stored, so a counter is enough.
   // The upper half of the id range keeps clear of compressors registered by other code.
   static std::atomic<std::uint32_t> gNextModelId{0x80000000u};
   // The trainer takes whole elements only.
   sampleSize -= sampleSize % static_cast<std::size_t>(width);
   const std::uint32_t candidateId = gNextModelId.fetch_add(1);
   if (R__Spectra8OpenZlTrainAndRegister(candidateId, sample, sampleSize, width)) {
      modelId = candidateId;
   } else {
      static std::once_flag gWarned;
      std::call_once(gWarned, [physicalColumnId] {
         R__LOG_WARNING(ROOT::Internal::NTupleLog())
            << "OpenZL training failed for column " << physicalColumnId
            << "; columns without a trained compressor use the generic OpenZL graph. The training runs the `zli` "
               "tool, which has to be on PATH or named by the SPECTRA8_ZLI environment variable.";
      });
   }
#else
   (void)sample;
   (void)sampleSize;
   (void)width;
#endif
   fOpenZlModelIds[physicalColumnId] = modelId;
   return modelId;
}

void ROOT::Internal::RPagePersistentSink::TrainPendingColumnProfiles()
{
   std::lock_guard<std::mutex> lock(*fProfileMutex);
#ifdef R__HAS_SPECTRA8
   // OpenZL compressors are not part of the header, so their samples keep filling after it is committed.
   if (Spectra8UsesOpenZl())
      return;
   if (!fHeaderCommitted) {
      const auto &descriptor = fDescriptorBuilder.GetDescriptor();
      for (auto &[columnId, sample] : fProfileSamples) {
         if (GetColumnProfileId(columnId) != 0 || columnId >= descriptor.GetNPhysicalColumns())
            continue;
         const auto stride = DetermineStrideForColumnType(descriptor.GetColumnDescriptor(columnId).GetType());
         if (stride <= 0 || sample.size() < static_cast<std::size_t>(stride) * 16)
            continue;
         TrainColumnProfile(columnId, sample.data(), sample.size(), stride);
      }
   }
#endif
   fProfileSamples.clear();
   fProfileSampleBytes = 0;
}

std::uint32_t ROOT::Internal::RPagePersistentSink::GetColumnProfileId(ROOT::DescriptorId_t physicalColumnId) const
{
   if (physicalColumnId < fDescriptorBuilder.GetDescriptor().GetNPhysicalColumns()) {
      const auto &colDesc = fDescriptorBuilder.GetDescriptor().GetColumnDescriptor(physicalColumnId);
      if (const auto &ctx = colDesc.GetCompressionContext(); ctx.has_value()) {
         return ctx->GetProfileId();
      }
   }
   return 0;
}

void ROOT::Internal::RPagePersistentSink::CommitSealedPage(ROOT::DescriptorId_t physicalColumnId,
                                                           const RSealedPage &sealedPage)
{
   fOpenColumnRanges.at(physicalColumnId).IncrementNElements(sealedPage.GetNElements());

   ROOT::RClusterDescriptor::RPageInfo pageInfo;
   pageInfo.SetNElements(sealedPage.GetNElements());
   pageInfo.SetLocator(CommitSealedPageImpl(physicalColumnId, sealedPage));
   pageInfo.SetHasChecksum(sealedPage.GetHasChecksum());
   fOpenPageRanges.at(physicalColumnId).GetPageInfos().emplace_back(pageInfo);
}

std::vector<ROOT::RNTupleLocator>
ROOT::Internal::RPagePersistentSink::CommitSealedPageVImpl(std::span<RSealedPageGroup> ranges,
                                                           const std::vector<bool> &mask)
{
   std::vector<ROOT::RNTupleLocator> locators;
   locators.reserve(mask.size());
   std::size_t i = 0;
   for (auto &range : ranges) {
      for (auto sealedPageIt = range.fFirst; sealedPageIt != range.fLast; ++sealedPageIt) {
         if (mask[i++])
            locators.push_back(CommitSealedPageImpl(range.fPhysicalColumnId, *sealedPageIt));
      }
   }
   locators.shrink_to_fit();
   return locators;
}

void ROOT::Internal::RPagePersistentSink::CommitSealedPageV(std::span<RSealedPageGroup> ranges)
{
   /// Used in the `originalPages` map
   struct RSealedPageLink {
      const RSealedPage *fSealedPage = nullptr; ///< Points to the first occurrence of a page with a specific checksum
      std::size_t fLocatorIdx = 0;              ///< The index in the locator vector returned by CommitSealedPageVImpl()
   };

   std::vector<bool> mask;
   // For every sealed page, stores the corresponding index in the locator vector returned by CommitSealedPageVImpl()
   std::vector<std::size_t> locatorIndexes;
   // Maps page checksums to the first sealed page with that checksum
   std::unordered_map<std::uint64_t, RSealedPageLink> originalPages;
   std::size_t iLocator = 0;
   for (auto &range : ranges) {
      const auto rangeSize = std::distance(range.fFirst, range.fLast);
      mask.reserve(mask.size() + rangeSize);
      locatorIndexes.reserve(locatorIndexes.size() + rangeSize);

      for (auto sealedPageIt = range.fFirst; sealedPageIt != range.fLast; ++sealedPageIt) {
         if (!fFeatures.fCanMergePages || !GetWriteOptions().GetEnableSamePageMerging()) {
            mask.emplace_back(true);
            locatorIndexes.emplace_back(iLocator++);
            continue;
         }
         // Same page merging requires page checksums - this is checked in the write options
         R__ASSERT(sealedPageIt->GetHasChecksum());

         const auto chk = sealedPageIt->GetChecksum().Unwrap();
         auto itr = originalPages.find(chk);
         if (itr == originalPages.end()) {
            originalPages.insert({chk, {&(*sealedPageIt), iLocator}});
            mask.emplace_back(true);
            locatorIndexes.emplace_back(iLocator++);
            continue;
         }

         const auto *p = itr->second.fSealedPage;
         if ((sealedPageIt->GetDataSize() != p->GetDataSize()) ||
             (memcmp(sealedPageIt->GetBuffer(), p->GetBuffer(), p->GetDataSize()) != 0)) {
            mask.emplace_back(true);
            locatorIndexes.emplace_back(iLocator++);
            continue;
         }

         mask.emplace_back(false);
         locatorIndexes.emplace_back(itr->second.fLocatorIdx);
      }

      mask.shrink_to_fit();
      locatorIndexes.shrink_to_fit();
   }

   auto locators = CommitSealedPageVImpl(ranges, mask);
   unsigned i = 0;

   for (auto &range : ranges) {
      for (auto sealedPageIt = range.fFirst; sealedPageIt != range.fLast; ++sealedPageIt) {
         fOpenColumnRanges.at(range.fPhysicalColumnId).IncrementNElements(sealedPageIt->GetNElements());

         ROOT::RClusterDescriptor::RPageInfo pageInfo;
         pageInfo.SetNElements(sealedPageIt->GetNElements());
         pageInfo.SetLocator(locators[locatorIndexes[i++]]);
         pageInfo.SetHasChecksum(sealedPageIt->GetHasChecksum());
         fOpenPageRanges.at(range.fPhysicalColumnId).GetPageInfos().emplace_back(pageInfo);
      }
   }
}

ROOT::Internal::RPageSink::RStagedCluster
ROOT::Internal::RPagePersistentSink::StageCluster(ROOT::NTupleSize_t nNewEntries)
{
   EnsureHeaderCommitted();

   RStagedCluster stagedCluster;
   stagedCluster.fNBytesWritten = StageClusterImpl();
   stagedCluster.fNEntries = nNewEntries;

   for (unsigned int i = 0; i < fOpenColumnRanges.size(); ++i) {
      RStagedCluster::RColumnInfo columnInfo;
      columnInfo.fCompressionSettings = fOpenColumnRanges[i].GetCompressionSettings().value();
      if (fOpenColumnRanges[i].IsSuppressed()) {
         assert(fOpenPageRanges[i].GetPageInfos().empty());
         columnInfo.fPageRange.SetPhysicalColumnId(i);
         columnInfo.fIsSuppressed = true;
         // We reset suppressed columns to the state they would have if they were active (not suppressed).
         fOpenColumnRanges[i].SetNElements(0);
         fOpenColumnRanges[i].SetIsSuppressed(false);
      } else {
         std::swap(columnInfo.fPageRange, fOpenPageRanges[i]);
         fOpenPageRanges[i].SetPhysicalColumnId(i);

         columnInfo.fNElements = fOpenColumnRanges[i].GetNElements();
         fOpenColumnRanges[i].SetNElements(0);
      }
      stagedCluster.fColumnInfos.push_back(std::move(columnInfo));
   }

   return stagedCluster;
}

void ROOT::Internal::RPagePersistentSink::CommitStagedClusters(std::span<RStagedCluster> clusters)
{
   for (const auto &cluster : clusters) {
      RClusterDescriptorBuilder clusterBuilder;
      clusterBuilder.ClusterId(fPrevGroupNClusters + fDescriptorBuilder.GetDescriptor().GetNActiveClusters())
         .FirstEntryIndex(fPrevClusterNEntries)
         .NEntries(cluster.fNEntries);
      for (const auto &columnInfo : cluster.fColumnInfos) {
         const auto colId = columnInfo.fPageRange.GetPhysicalColumnId();
         fNPagesInGroup += columnInfo.fPageRange.GetPageInfos().size();
         if (columnInfo.fIsSuppressed) {
            assert(columnInfo.fPageRange.GetPageInfos().empty());
            clusterBuilder.MarkSuppressedColumnRange(colId);
         } else {
            clusterBuilder.CommitColumnRange(colId, fOpenColumnRanges[colId].GetFirstElementIndex(),
                                             columnInfo.fCompressionSettings, columnInfo.fPageRange);
            fOpenColumnRanges[colId].IncrementFirstElementIndex(columnInfo.fNElements);
         }
      }

      clusterBuilder.CommitSuppressedColumnRanges(fDescriptorBuilder.GetDescriptor()).ThrowOnError();
      for (const auto &columnInfo : cluster.fColumnInfos) {
         if (!columnInfo.fIsSuppressed)
            continue;
         const auto colId = columnInfo.fPageRange.GetPhysicalColumnId();
         // For suppressed columns, we need to reset the first element index to the first element of the next (upcoming)
         // cluster. This information has been determined for the committed cluster descriptor through
         // CommitSuppressedColumnRanges(), so we can use the information from the descriptor.
         const auto &columnRangeFromDesc = clusterBuilder.GetColumnRange(colId);
         fOpenColumnRanges[colId].SetFirstElementIndex(columnRangeFromDesc.GetFirstElementIndex() +
                                                       columnRangeFromDesc.GetNElements());
      }

      fDescriptorBuilder.AddCluster(clusterBuilder.MoveDescriptor().Unwrap());
      fPrevClusterNEntries += cluster.fNEntries;
      const auto &writeOpts = GetWriteOptions();
      if (fNPagesInGroup > writeOpts.GetClusterGroupPageThreshold() && writeOpts.GetClusterGroupPageThreshold() > 0) {
         CommitClusterGroup();
      }
   }
}

void ROOT::Internal::RPagePersistentSink::CommitClusterGroup()
{
   const auto &descriptor = fDescriptorBuilder.GetDescriptor();

   const auto nClusters = descriptor.GetNActiveClusters();
   if (nClusters == 0) {
      assert(fNPagesInGroup == 0);
      return;
   }

   std::vector<ROOT::DescriptorId_t> physClusterIDs;
   physClusterIDs.reserve(nClusters);
   for (ROOT::NTupleSize_t i = 0; i < nClusters; ++i) {
      physClusterIDs.emplace_back(fSerializationContext.MapClusterId(fPrevGroupNClusters + i));
   }

   auto szPageList =
      RNTupleSerializer::SerializePageList(nullptr, descriptor, physClusterIDs, fSerializationContext).Unwrap();
   auto bufPageList = MakeUninitArray<unsigned char>(szPageList);
   RNTupleSerializer::SerializePageList(bufPageList.get(), descriptor, physClusterIDs, fSerializationContext);

   const auto clusterGroupId = descriptor.GetNClusterGroups();
   const auto locator = CommitClusterGroupImpl(bufPageList.get(), szPageList);
   RClusterGroupDescriptorBuilder cgBuilder;
   cgBuilder.ClusterGroupId(clusterGroupId).PageListLocator(locator).PageListLength(szPageList);
   const auto &firstClusterDesc = descriptor.GetClusterDescriptor(fPrevGroupNClusters);
   const auto &lastClusterDesc = descriptor.GetClusterDescriptor(fPrevGroupNClusters + nClusters - 1);
   cgBuilder.MinEntry(firstClusterDesc.GetFirstEntryIndex())
      .EntrySpan(lastClusterDesc.GetFirstEntryIndex() + lastClusterDesc.GetNEntries() -
                 firstClusterDesc.GetFirstEntryIndex())
      .NClusters(nClusters);
   std::vector<ROOT::DescriptorId_t> clusterIds;
   clusterIds.reserve(nClusters);
   for (ROOT::NTupleSize_t i = 0; i < nClusters; ++i) {
      clusterIds.emplace_back(fPrevGroupNClusters + i);
   }
   cgBuilder.AddSortedClusters(clusterIds);
   fDescriptorBuilder.AddClusterGroup(cgBuilder.MoveDescriptor().Unwrap());
   fSerializationContext.MapClusterGroupId(clusterGroupId);
   fDescriptorBuilder.GetDescriptor().DropClusterGroupDetails(clusterGroupId);

   fPrevGroupNClusters += nClusters;
   fNPagesInGroup = 0;
}

void ROOT::Internal::RPagePersistentSink::CommitAttributeSet(std::string_view attrSetName,
                                                             const RNTupleLink &attrAnchorInfo)
{
   using namespace ROOT::Internal::RNTupleAttributes;

   RNTupleAttrSetDescriptorBuilder attrSetDescBuilder;
   auto attrSetDesc = attrSetDescBuilder.SchemaVersion(kSchemaVersionMajor, kSchemaVersionMinor)
                         .AnchorLength(attrAnchorInfo.fLength)
                         .AnchorLocator(attrAnchorInfo.fLocator)
                         .Name(attrSetName)
                         .MoveDescriptor()
                         .Unwrap();
   fDescriptorBuilder.AddAttributeSet(std::move(attrSetDesc)).ThrowOnError();
}

ROOT::Internal::RNTupleLink ROOT::Internal::RPagePersistentSink::CommitDatasetImpl()
{
   EnsureHeaderCommitted();

   if (!fInfosOfStreamerFields.empty()) {
      // De-duplicate extra type infos before writing. Usually we won't have them already in the descriptor, but
      // this may happen when we are writing back an already-existing RNTuple, e.g. when doing incremental merging.
      for (const auto &etDesc : fDescriptorBuilder.GetDescriptor().GetExtraTypeInfoIterable()) {
         if (etDesc.GetContentId() == EExtraTypeInfoIds::kStreamerInfo) {
            // The specification mandates that the type name for a kStreamerInfo should be empty and the type version
            // should be zero.
            R__ASSERT(etDesc.GetTypeName().empty());
            R__ASSERT(etDesc.GetTypeVersion() == 0);
            auto etInfo = RNTupleSerializer::DeserializeStreamerInfos(etDesc.GetContent()).Unwrap();
            fInfosOfStreamerFields.merge(etInfo);
         }
      }

      RExtraTypeInfoDescriptorBuilder extraInfoBuilder;
      extraInfoBuilder.ContentId(EExtraTypeInfoIds::kStreamerInfo)
         .Content(RNTupleSerializer::SerializeStreamerInfos(fInfosOfStreamerFields));
      fDescriptorBuilder.ReplaceExtraTypeInfo(extraInfoBuilder.MoveDescriptor().Unwrap());
   }

   const auto &descriptor = fDescriptorBuilder.GetDescriptor();

   auto szFooter = RNTupleSerializer::SerializeFooter(nullptr, descriptor, fSerializationContext).Unwrap();
   auto bufFooter = MakeUninitArray<unsigned char>(szFooter);
   RNTupleSerializer::SerializeFooter(bufFooter.get(), descriptor, fSerializationContext);

   return CommitDatasetImpl(bufFooter.get(), szFooter);
}

void ROOT::Internal::RPagePersistentSink::EnableDefaultMetrics(const std::string &prefix)
{
   fMetrics = RNTupleMetrics(prefix);
   fCounters = std::make_unique<RCounters>(RCounters{
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("nPageCommitted", "", "number of pages committed to storage"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("szWritePayload", "B", "volume written for committed pages"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("szZip", "B", "volume before zipping"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("timeWallWrite", "ns", "wall clock time spent writing"),
      *fMetrics.MakeCounter<RNTupleAtomicCounter *>("timeWallZip", "ns", "wall clock time spent compressing"),
      *fMetrics.MakeCounter<RNTupleTickCounter<RNTupleAtomicCounter> *>("timeCpuWrite", "ns", "CPU time spent writing"),
      *fMetrics.MakeCounter<RNTupleTickCounter<RNTupleAtomicCounter> *>("timeCpuZip", "ns",
                                                                        "CPU time spent compressing")});
}
