#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-capability.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <map>
#include <string>
#include <system_error>
#include <utility>

namespace ndnsf::di {
namespace {


void
fail(const std::string& code, const std::string& detail)
{
  throw StoredModelManifestError(code + ": " + detail);
}

void
requireIndexManifest(const NativeStoredModelMultiObjectIndex& index,
                     const NativeStoredModelManifest& manifest)
{
  if (index.manifestDigest().empty() ||
      index.manifestDigest() != nativeStoredModelManifestDigest(manifest))
    fail("DI_STORED_MODEL_MANIFEST_BINDING", "the manifest differs from the admitted index");
}

} // namespace


namespace {

constexpr std::size_t MAX_JOURNAL_BYTES = 1U << 20;
constexpr char JOURNAL_SCHEMA[] = "ndnsf-di-multi-publication-journal-v2";

NativeJson
referenceJson(const NativeStoredModelReference& reference)
{
  reference.validate();
  return NativeJson{
    {"producer", reference.producer.toUri(ndn::name::UriFormat::CANONICAL)},
    {"repository", reference.repository.toUri(ndn::name::UriFormat::CANONICAL)},
    {"rootName", reference.rootName.toUri(ndn::name::UriFormat::CANONICAL)},
    {"rootWireDigest", reference.rootWireDigest},
  };
}

NativeStoredModelReference
referenceFromJson(const NativeJson& value)
{
  if (!value.is_object() || value.size() != 4 ||
      !value.at("producer").is_string() || !value.at("repository").is_string() ||
      !value.at("rootName").is_string() || !value.at("rootWireDigest").is_string())
    fail("DI_STORED_JOURNAL_INVALID", "invalid stored-model reference");
  NativeStoredModelReference reference;
  reference.producer = ndn::Name(value.at("producer").get<std::string>());
  reference.repository = ndn::Name(value.at("repository").get<std::string>());
  reference.rootName = ndn::Name(value.at("rootName").get<std::string>());
  reference.rootWireDigest = value.at("rootWireDigest").get<std::string>();
  reference.validate();
  return reference;
}

const NativeStoredModelPart&
declaredPart(const NativeStoredModelManifest& manifest, const std::string& partId)
{
  for (const auto& part : manifest.parts) {
    if (part.partId == partId)
      return part;
  }
  fail("DI_STORED_JOURNAL_UNDECLARED_PART", "part " + partId + " is not declared by the manifest");
  throw std::logic_error("unreachable");
}

} // namespace

NativeStoredModelMultiPublicationJournal::NativeStoredModelMultiPublicationJournal(
  NativeStoredModelManifest manifest, std::filesystem::path path)
  : m_manifest(std::move(manifest))
  , m_path(std::move(path))
{
  nativeValidateStoredModelManifest(m_manifest);
}

NativeStoredModelMultiPublicationJournal
NativeStoredModelMultiPublicationJournal::open(const std::filesystem::path& path,
                                               const NativeStoredModelManifest& manifest)
{
  nativeValidateStoredModelManifest(manifest);
  NativeStoredModelMultiPublicationJournal journal(manifest, path);
  if (!std::filesystem::exists(path)) {
    journal.flush();
    return journal;
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream)
    fail("DI_STORED_JOURNAL_IO", "cannot read the journal file");
  std::string wire((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  if (wire.size() > MAX_JOURNAL_BYTES)
    fail("DI_STORED_JOURNAL_OVERSIZED", "journal exceeds the byte limit");
  NativeJson value;
  try {
    value = nativeParseJson(wire, 8);
  }
  catch (const std::exception& error) {
    fail("DI_STORED_JOURNAL_JSON", error.what());
  }
  if (!value.is_object() || value.size() < 3 || value.size() > 5 ||
      value.value("schema", std::string()) != JOURNAL_SCHEMA ||
      !value.contains("modelDigest") || !value.at("modelDigest").is_string() ||
      !value.contains("manifestDigest") || !value.at("manifestDigest").is_string() ||
      !value.contains("parts") || !value.at("parts").is_array())
    fail("DI_STORED_JOURNAL_SCHEMA", "unsupported journal payload");
  if (value.at("modelDigest").get<std::string>() != manifest.modelDigest)
    fail("DI_STORED_JOURNAL_MODEL", "journal belongs to another model");
  // The journal binds the complete manifest identity (parts, budgets, covers):
  // a same-model layout change must not resume and reuse the previous part
  // receipts.
  if (value.at("manifestDigest").get<std::string>() !=
      nativeStoredModelManifestDigest(manifest))
    fail("DI_STORED_JOURNAL_MANIFEST", "journal belongs to another manifest layout");
  std::size_t expected = 1;
  for (const auto& item : value.at("parts")) {
    if (!item.is_object() || item.size() != 3 ||
        !item.value("partId", std::string()).size())
      fail("DI_STORED_JOURNAL_INVALID", "invalid part record");
    const auto partId = item.at("partId").get<std::string>();
    if (partId != std::to_string(expected))
      fail("DI_STORED_JOURNAL_ORDER", "part records are not contiguous from 1");
    ++expected;
    const auto& part = declaredPart(manifest, partId);
    const auto publication = referenceFromJson(item.at("publication"));
    if (!item.at("objectCount").is_number_unsigned() ||
        item.at("objectCount").get<std::uint64_t>() != part.objectCount)
      fail("DI_STORED_JOURNAL_OBJECTS", "recorded object count differs from the manifest");
    if (std::find_if(journal.m_parts.begin(), journal.m_parts.end(),
                     [&] (const auto& record) { return record.partId == partId; }) !=
        journal.m_parts.end())
      fail("DI_STORED_JOURNAL_DUPLICATE", "duplicate part record");
    journal.m_parts.push_back(NativeStoredModelPartRecord{partId, publication, part.objectCount});
  }
  if (value.contains("meta")) {
    if (!journal.readyForMeta())
      fail("DI_STORED_JOURNAL_META_EARLY", "journal commits meta before every weight part");
    journal.m_meta = referenceFromJson(value.at("meta"));
  }
  return journal;
}

std::string
NativeStoredModelMultiPublicationJournal::encode() const
{
  NativeJson parts = NativeJson::array();
  for (const auto& record : m_parts) {
    parts.push_back(NativeJson{{"partId", record.partId},
                               {"publication", referenceJson(record.publication)},
                               {"objectCount", record.objectCount}});
  }
  NativeJson value{{"schema", JOURNAL_SCHEMA},
                   {"modelDigest", m_manifest.modelDigest},
                   {"manifestDigest", nativeStoredModelManifestDigest(m_manifest)},
                   {"parts", std::move(parts)}};
  if (m_meta)
    value["meta"] = referenceJson(*m_meta);
  return nativeCanonicalJson(value);
}

void
NativeStoredModelMultiPublicationJournal::flush() const
{
  const auto wire = encode();
  if (wire.size() > MAX_JOURNAL_BYTES)
    fail("DI_STORED_JOURNAL_OVERSIZED", "journal exceeds the byte limit");
  // Durable private replace: fsyncs the temporary file and the parent directory
  // before the rename, so a crash cannot leave a torn "durable" part record.
  try {
    detail::writePrivateCheckpointBytes(m_path, wire);
  }
  catch (const std::exception& error) {
    fail("DI_STORED_JOURNAL_IO", std::string("cannot write the journal file: ") + error.what());
  }
}

bool
NativeStoredModelMultiPublicationJournal::hasPart(const std::string& partId) const
{
  return std::any_of(m_parts.begin(), m_parts.end(),
                     [&] (const auto& record) { return record.partId == partId; });
}

void
NativeStoredModelMultiPublicationJournal::record(const std::string& partId,
                                                 const NativeStoredModelPublication& publication)
{
  if (hasPart(partId))
    fail("DI_STORED_JOURNAL_DUPLICATE", "part " + partId + " is already recorded");
  const auto& part = declaredPart(m_manifest, partId);
  publication.handle.validate();
  if (publication.objectCount != part.objectCount)
    fail("DI_STORED_JOURNAL_OBJECTS", "publication object count differs from the manifest");
  NativeStoredModelReference reference(publication.handle);
  m_parts.push_back(NativeStoredModelPartRecord{partId, std::move(reference), part.objectCount});
  flush();
}

bool
NativeStoredModelMultiPublicationJournal::readyForMeta() const
{
  return m_parts.size() == m_manifest.parts.size();
}

void
NativeStoredModelMultiPublicationJournal::commitMeta(
  const NativeStoredModelReference& metaReference)
{
  if (!readyForMeta())
    fail("DI_STORED_JOURNAL_META_EARLY", "weight parts are not all durable yet");
  metaReference.validate();
  if (m_meta) {
    if (m_meta->rootName != metaReference.rootName ||
        m_meta->rootWireDigest != metaReference.rootWireDigest)
      fail("DI_STORED_JOURNAL_DUPLICATE", "a different meta part is already committed");
    return;
  }
  m_meta = metaReference;
  flush();
}


namespace {

/** Resolve every recorded part to its retained private handle and verify it.
 *  A resumed attempt must prove each handle belongs to the durable record and can
 *  actually open the part before any new part or meta is published.
 */
std::map<std::string, NativeStoredModelHandle>
resolveRecordedParts(const std::vector<NativeStoredModelPart>& declaredParts,
                     const NativeStoredModelMultiPublicationJournal& journal,
                     const std::map<std::string, NativeStoredModelHandle>* resumed,
                     const NativeStoredModelPacketIo& io, const ndn::Name& producer)
{
  std::map<std::string, NativeStoredModelHandle> resolved;
  for (const auto& part : declaredParts) {
    if (!journal.hasPart(part.partId))
      continue;
    if (resumed == nullptr || resumed->count(part.partId) == 0)
      fail("DI_STORED_MULTI_PUBLICATION_RESUME_HANDLE_REQUIRED",
           "resuming part " + part.partId + " requires its retained private handle");
    const auto& handle = resumed->at(part.partId);
    handle.validate();
    if (handle.producer != producer)
      fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE",
           "a resumed part handle belongs to another producer");
    const auto record = std::find_if(journal.parts().begin(), journal.parts().end(),
                                     [&] (const auto& entry) {
                                       return entry.partId == part.partId;
                                     });
    if (record == journal.parts().end() ||
        static_cast<const NativeStoredModelReference&>(handle).rootName !=
          record->publication.rootName ||
        handle.rootWireDigest != record->publication.rootWireDigest)
      fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE",
           "a resumed part handle differs from the durable record");
    try {
      const auto catalog = nativeLoadStoredModelCatalog(handle, io);
      if (catalog.objects().empty())
        fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE", "a resumed part has no object");
      (void)nativeReadStoredModelObject(handle, catalog, catalog.objects().begin()->first, io);
    }
    catch (const StoredModelManifestError&) {
      throw;
    }
    catch (const std::exception& error) {
      fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE",
           std::string("a resumed part handle cannot open its part: ") + error.what());
    }
    resolved.emplace(part.partId, handle);
  }
  return resolved;
}

} // namespace

NativeStoredModelMultiPublicationResult
nativePublishStoredModelMultiPart(ndn::KeyChain& keyChain, const ndn::Name& producer,
                                  const ndn::Name& repository, const ndn::Name& metaPrefix,
                                  const NativeStoredModelManifest& manifest,
                                  const std::filesystem::path& journalPath,
                                  const std::function<NativeStoredModelPublication(
                                    const NativeStoredModelPart&)>& publishPart,
                                  const NativeStoredModelPacketIo& io,
                                  const std::map<std::string, NativeStoredModelHandle>*
                                    resumedPartHandles,
                                  const std::filesystem::path* metaPreparationState,
                                  const std::vector<NativeStoredModelObjectPlacement>*
                                    expectedObjects)
{
  if (!publishPart)
    fail("DI_STORED_MULTI_PUBLICATION_CALLBACK", "no part publisher was supplied");
  // The declared object set must place into the sealed parts before the journal
  // or Repo sees anything: object identity, budgets and coverage are checked on
  // the same manifest the meta part will reference.
  std::vector<std::set<std::string>> expectedIdsByPart;
  std::vector<std::uint64_t> expectedBytesByPart;
  if (expectedObjects != nullptr) {
    std::vector<std::vector<std::string>> idsByPart;
    try {
      idsByPart = nativePlanStoredModelObjectParts(manifest, *expectedObjects);
    }
    catch (const StoredModelManifestError&) {
      throw;
    }
    catch (const std::exception& error) {
      fail("DI_STORED_MULTI_PUBLICATION_OBJECTS", error.what());
    }
    for (std::size_t index = 0; index < manifest.parts.size(); ++index) {
      if (idsByPart.at(index).size() != manifest.parts.at(index).objectCount)
        fail("DI_STORED_MULTI_PUBLICATION_OBJECTS",
             "part " + manifest.parts.at(index).partId +
             " object count differs from the declared manifest");
      expectedIdsByPart.emplace_back(idsByPart.at(index).begin(),
                                    idsByPart.at(index).end());
      std::uint64_t bytes = 0;
      for (const auto& object : *expectedObjects)
        if (expectedIdsByPart.back().count(object.objectId)) bytes += object.bytes;
      // The sealed part budget is the exact material of the plan, not an
      // arbitrary upper bound: a mismatch would publish a differently sized part.
      if (manifest.parts.at(index).materialBytes != bytes)
        fail("DI_STORED_MULTI_PUBLICATION_OBJECTS",
             "part " + manifest.parts.at(index).partId +
             " materialBytes differs from the planned object bytes");
      expectedBytesByPart.push_back(bytes);
    }
  }
  // Bind the expected object set to what the part publication actually stored:
  // the catalog ids and the publication's plaintext byte count must match.
  const auto validatePublishedPart = [&] (const NativeStoredModelPublication& publication,
                                          const NativeStoredModelPart& part) {
    std::optional<NativeStoredModelCatalog> catalog;
    try {
      catalog = nativeLoadStoredModelCatalog(publication.handle, io);
    }
    catch (const std::exception& error) {
      fail("DI_STORED_MULTI_PUBLICATION_OBJECTS",
           std::string("published part cannot be read back: ") + error.what());
    }
    if (catalog->modelDigest() != manifest.modelDigest)
      fail("DI_STORED_MULTI_PUBLICATION_MODEL",
           "part " + part.partId + " was published for another model digest");
    if (expectedObjects == nullptr)
      return;
    const auto index = static_cast<std::size_t>(std::stoull(part.partId)) - 1;
    std::set<std::string> actualIds;
    for (const auto& item : catalog->objects()) actualIds.insert(item.first);
    if (actualIds != expectedIdsByPart.at(index))
      fail("DI_STORED_MULTI_PUBLICATION_OBJECTS",
           "part " + part.partId + " published a different object set than planned");
    if (publication.sourceBytes != expectedBytesByPart.at(index))
      fail("DI_STORED_MULTI_PUBLICATION_OBJECTS",
           "part " + part.partId + " published different plaintext bytes than planned");
  };
  auto journal = NativeStoredModelMultiPublicationJournal::open(journalPath, manifest);
  if (journal.metaCommitted()) {
    if (metaPreparationState == nullptr)
      fail("DI_STORED_MULTI_PUBLICATION_META_COMMITTED",
           "the journal already committed a meta part; recover it through its preparation state");
    if (!std::filesystem::exists(*metaPreparationState))
      fail("DI_STORED_MULTI_PUBLICATION_META_STATE",
           "the meta preparation state is missing; refuse to republish a committed meta");
    auto resolved = resolveRecordedParts(manifest.parts, journal, resumedPartHandles, io, producer);
    if (resolved.size() != manifest.parts.size())
      fail("DI_STORED_MULTI_PUBLICATION_RESUME_HANDLE_REQUIRED",
           "recovering a committed meta requires every part handle");
    auto meta = nativePublishStoredModelManifest(keyChain, producer, repository, metaPrefix,
                                                 manifest, io, metaPreparationState);
    if (!journal.meta().has_value() ||
        meta.publication.handle.rootName != journal.meta()->rootName ||
        meta.publication.handle.rootWireDigest != journal.meta()->rootWireDigest)
      fail("DI_STORED_MULTI_PUBLICATION_META_STATE",
           "the recovered meta publication differs from the journal record");
    NativeStoredModelMultiPublicationResult result;
    result.handle = meta.publication.handle;
    result.handle.parts.clear();
    for (const auto& part : manifest.parts) {
      const auto found = resolved.find(part.partId);
      if (found == resolved.end())
        fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE", "a recovered part handle is missing");
      NativeStoredModelPartReference reference;
      reference.partId = part.partId;
      static_cast<NativeStoredModelReference&>(reference.publication) = found->second;
      reference.masterKey = found->second.masterKey;
      result.handle.parts.push_back(std::move(reference));
    }
    result.handle.validate();
    result.manifest = nativeLoadStoredModelManifest(result.handle, io);
    result.manifestDigest = nativeStoredModelManifestDigest(result.manifest);
    result.metaPublication = meta.publication;
    return result;
  }

  auto publishedHandles = resolveRecordedParts(manifest.parts, journal, resumedPartHandles, io,
                                               producer);
  for (const auto& part : manifest.parts) {
    if (journal.hasPart(part.partId))
      continue;
    const auto publication = publishPart(part);
    if (publication.objectCount != part.objectCount)
      fail("DI_STORED_MULTI_PUBLICATION_SHAPE",
           "part " + part.partId + " published an unexpected object count");
    validatePublishedPart(publication, part);
    publishedHandles.emplace(part.partId, publication.handle);
    journal.record(part.partId, publication);
  }
  if (!journal.readyForMeta())
    fail("DI_STORED_MULTI_PUBLICATION_INCOMPLETE", "weight parts are not all durable yet");
  if (publishedHandles.size() != manifest.parts.size())
    fail("DI_STORED_MULTI_PUBLICATION_RESUME_HANDLE_REQUIRED",
         "every declared part needs a private handle before the meta part is published");
  for (const auto& part : manifest.parts) {
    const auto found = publishedHandles.find(part.partId);
    if (found == publishedHandles.end())
      fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE", "a part handle is missing");
    NativeStoredModelPartReference reference;
    reference.partId = part.partId;
    static_cast<NativeStoredModelReference&>(reference.publication) = found->second;
    reference.masterKey = found->second.masterKey;
    reference.validate();
    if (reference.publication.producer != producer)
      fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE",
           "a part publication belongs to another producer");
  }

  // Reconcile the caller-planned manifest with the durable receipts: a meta part
  // may only reference the root names and wire digests that were actually
  // published, otherwise a meta could point at an unrelated weight part.
  auto reconciled = manifest;
  reconciled.producer = producer;
  for (auto& part : reconciled.parts) {
    const auto record = std::find_if(journal.parts().begin(), journal.parts().end(),
                                     [&] (const auto& entry) {
                                       return entry.partId == part.partId;
                                     });
    if (record == journal.parts().end())
      fail("DI_STORED_MULTI_PUBLICATION_INCOMPLETE", "a declared part has no durable record");
    if (record->publication.producer != producer ||
        record->publication.repository != repository)
      fail("DI_STORED_MULTI_PUBLICATION_PART_IDENTITY",
           "part " + part.partId + " was published under another producer/repository");
    if (record->objectCount != part.objectCount)
      fail("DI_STORED_MULTI_PUBLICATION_SHAPE",
           "part " + part.partId + " record differs from the manifest");
    part.root = record->publication.rootName;
    part.rootWireDigest = record->publication.rootWireDigest;
    part.producer = record->publication.producer;
  }

  // Without a caller-supplied preparation state, keep a deterministic one beside
  // the journal. A crash after the Repo meta commit but before the journal record
  // then resumes the same immutable meta publication instead of republishing it
  // under a fresh key.
  std::filesystem::path defaultMetaState = journalPath;
  defaultMetaState += ".meta";
  const auto* metaState = metaPreparationState != nullptr ? metaPreparationState
                                                          : &defaultMetaState;
  auto meta = nativePublishStoredModelManifest(keyChain, producer, repository, metaPrefix,
                                               reconciled, io, metaState);
  journal.commitMeta(meta.publication.handle);

  NativeStoredModelMultiPublicationResult result;
  result.handle = meta.publication.handle;
  // A fresh run knows every part's master key and can fill the v2 handle parts.
  // A resumed run only has durable references (keys are not persisted in the
  // journal), so it keeps the meta-only handle rather than inventing keys; the
  // export path refuses a non-v1 handle until v2 part-key persistence lands.
  if (publishedHandles.size() == manifest.parts.size()) {
    result.handle.parts.clear();
    for (const auto& part : manifest.parts) {
      const auto found = publishedHandles.find(part.partId);
      if (found == publishedHandles.end())
        fail("DI_STORED_MULTI_PUBLICATION_PART_HANDLE", "a part handle is missing");
      NativeStoredModelPartReference reference;
      reference.partId = part.partId;
      static_cast<NativeStoredModelReference&>(reference.publication) =
        static_cast<const NativeStoredModelReference&>(found->second);
      reference.masterKey = found->second.masterKey;
      result.handle.parts.push_back(std::move(reference));
    }
    result.handle.validate();
  }
  result.manifest = meta.manifest;
  result.manifestDigest = meta.manifestDigest;
  result.metaPublication = meta.publication;
  return result;
}

NativeStoredModelMultiObjectIndex
NativeStoredModelMultiObjectIndex::build(const NativeStoredModelHandle& model,
                                         const NativeStoredModelPacketIo& io)
{
  model.validate();
  NativeStoredModelMultiObjectIndex index;
  index.m_model = model;
  std::set<ndn::Name> names;
  std::optional<std::string> expectedModelDigest;
  if (!model.parts.empty()) {
    const auto manifest = nativeLoadStoredModelManifest(model, io);
    expectedModelDigest = manifest.modelDigest;
    index.m_manifestDigest = nativeStoredModelManifestDigest(manifest);
  }
  for (const auto& reference : model.partReferences()) {
    NativeStoredModelHandle partHandle;
    static_cast<NativeStoredModelReference&>(partHandle) = reference.publication;
    partHandle.masterKey = reference.masterKey;
    auto catalog = nativeLoadStoredModelCatalog(partHandle, io);
    if (expectedModelDigest.has_value() && catalog.modelDigest() != *expectedModelDigest)
      fail("DI_STORED_MODEL_MULTI_INDEX", "a part belongs to another model");
    auto part = std::make_shared<Part>(Part{reference.partId, partHandle, catalog});
    for (const auto& [objectId, object] : part->catalog.objects()) {
      if (!names.insert(object.object.name).second)
        fail("DI_STORED_MODEL_MULTI_INDEX", "two parts publish the same object name");
      index.m_entries.push_back(Entry{part, objectId});
    }
    index.m_parts.push_back(part);
  }
  if (index.m_entries.empty())
    fail("DI_STORED_MODEL_MULTI_INDEX", "the model has no object");
  return index;
}

const NativeStoredModelMultiObjectIndex::Entry&
NativeStoredModelMultiObjectIndex::lookup(const ndn::Name& objectName) const
{
  for (const auto& entry : m_entries)
    if (entry.part->catalog.objects().at(entry.objectId).object.name == objectName)
      return entry;
  fail("DI_STORED_MODEL_MULTI_INDEX", "the object does not belong to any weight part");
  return m_entries.front();
}

std::vector<std::uint8_t>
NativeStoredModelMultiObjectIndex::read(const ndn::Name& objectName,
                                        const NativeStoredModelPacketIo& io) const
{
  const auto& entry = lookup(objectName);
  return nativeReadStoredModelObject(entry.part->handle, entry.part->catalog, entry.objectId,
                                     io);
}

std::vector<NativeStoredModelPartView>
nativeExpandSelectedModelParts(const NativeStoredModelHandle& model,
                               const NativeStoredModelPacketIo& io,
                               const std::vector<std::string>& selectedPartIds)
{
  model.validate();
  if (selectedPartIds.empty() || model.parts.empty())
    fail("DI_STORED_MODEL_SELECTION_EMPTY", "no part was selected");
  std::set<std::string> selected;
  for (const auto& partId : selectedPartIds) {
    if (!selected.insert(partId).second)
      fail("DI_STORED_MODEL_SELECTION_DUPLICATE", "a part was selected twice");
  }
  // Meta first: the manifest must authenticate the part list before any part
  // catalog is opened.
  const auto manifest = nativeLoadStoredModelManifest(model, io);
  // partReferences() returns by value: keep owned copies, never pointers into
  // the temporary vector.
  std::map<std::string, NativeStoredModelPartReference> references;
  for (auto reference : model.partReferences())
    references.emplace(reference.partId, std::move(reference));
  for (const auto& partId : selected) {
    if (references.count(partId) == 0)
      fail("DI_STORED_MODEL_SELECTION_UNKNOWN", "a selected part is not in the model");
  }
  std::vector<NativeStoredModelPartView> views;
  views.reserve(selected.size());
  for (const auto& partId : selected) {
    const auto& reference = references.at(partId);
    NativeStoredModelHandle handle;
    static_cast<NativeStoredModelReference&>(handle) = reference.publication;
    handle.masterKey = reference.masterKey;
    auto catalog = nativeLoadStoredModelCatalog(handle, io);
    if (catalog.modelDigest() != manifest.modelDigest)
      fail("DI_STORED_MODEL_SELECTION_MISMATCH",
           "the selected part differs from the authenticated manifest");
    views.push_back(NativeStoredModelPartView{partId, std::move(handle), std::move(catalog)});
  }
  return views;
}

std::vector<std::uint8_t>
nativeReadSelectedModelObject(const std::vector<NativeStoredModelPartView>& parts,
                              const ndn::Name& objectName,
                              const NativeStoredModelPacketIo& io)
{
  for (const auto& part : parts)
    for (const auto& [objectId, object] : part.catalog.objects())
      if (object.object.name == objectName)
        return nativeReadStoredModelObject(part.handle, part.catalog, objectId, io);
  fail("DI_STORED_MODEL_SELECTION_UNKNOWN", "the object is not in a selected part");
  return {};
}

std::vector<NativeStoredModelIndexSelection>
nativeResolveModelIndexSelection(const NativeStoredModelMultiObjectIndex& index,
                                 const std::vector<ndn::Name>& requested,
                                 const std::vector<std::string>& selectedPartIds)
{
  if (selectedPartIds.empty())
    fail("DI_STORED_MODEL_SELECTION_EMPTY", "no part was selected");
  std::set<std::string> selected;
  for (const auto& partId : selectedPartIds) {
    if (!selected.insert(partId).second)
      fail("DI_STORED_MODEL_SELECTION_DUPLICATE", "a part was selected twice");
  }
  std::set<std::string> knownParts;
  for (const auto& entry : index.entries())
    knownParts.insert(entry.part->partId);
  for (const auto& partId : selected)
    if (knownParts.count(partId) == 0)
      fail("DI_STORED_MODEL_SELECTION_UNKNOWN", "a selected part is not in the model");
  std::vector<NativeStoredModelIndexSelection> resolved;
  resolved.reserve(requested.size());
  std::set<ndn::Name> seen;
  for (const auto& name : requested) {
    if (!seen.insert(name).second)
      fail("DI_STORED_MODEL_SELECTION_DUPLICATE", "an object was requested twice");
    const auto& entry = index.lookup(name);
    if (selected.count(entry.part->partId) == 0)
      fail("DI_STORED_MODEL_SELECTION_UNSELECTED",
           "a requested object belongs to an unselected part");
    resolved.push_back(NativeStoredModelIndexSelection{name, entry.part->partId});
  }
  return resolved;
}

std::vector<std::string>
nativeSelectedPartIdsForRoles(const NativeStoredModelManifest& manifest,
                              const std::vector<std::string>& roles)
{
  if (roles.empty())
    fail("DI_STORED_MODEL_SELECTION_EMPTY", "the assignment has no role");
  std::vector<std::string> parts;
  for (const auto& role : roles) {
    bool covered = false;
    for (const auto& part : manifest.parts) {
      const bool match = std::find(part.covers.begin(), part.covers.end(), role) !=
                         part.covers.end();
      covered = covered || match;
      if (match && std::find(parts.begin(), parts.end(), part.partId) == parts.end())
        parts.push_back(part.partId);
    }
    if (!covered)
      fail("DI_STORED_MODEL_SELECTION_UNCOVERED",
           "a role is not covered by any manifest part");
  }
  if (parts.empty())
    fail("DI_STORED_MODEL_SELECTION_EMPTY", "the roles cover no part");
  return parts;
}

std::vector<NativeStoredModelIndexSelection>
nativeResolveModelIndexSelectionForRoles(const NativeStoredModelMultiObjectIndex& index,
                                         const std::vector<ndn::Name>& requested,
                                         const NativeStoredModelManifest& manifest,
                                         const std::vector<std::string>& roles)
{
  requireIndexManifest(index, manifest);
  return nativeResolveModelIndexSelection(index, requested,
                                          nativeSelectedPartIdsForRoles(manifest, roles));
}

NativeModelObjectKeyIndexV2
nativeBuildModelObjectKeyIndexV2(const NativeStoredModelMultiObjectIndex& index,
                                 const NativeStoredModelManifest& manifest)
{
  requireIndexManifest(index, manifest);
  NativeModelObjectKeyIndexV2 result;
  result.v1.storedPublication = static_cast<const NativeStoredModelReference&>(
    index.model());
  std::map<std::string, std::string> rootDigestByPart;
  for (const auto& part : manifest.parts)
    rootDigestByPart.emplace(part.partId, part.rootWireDigest);
  for (const auto& entry : index.entries()) {
    const auto& object = entry.part->catalog.objects().at(entry.objectId);
    // The lease compares default-format names, so index with the same format.
    const auto name = object.object.name.toUri();
    const auto digest = rootDigestByPart.find(entry.part->partId);
    if (digest == rootDigestByPart.end())
      fail("DI_STORED_MODEL_KEY_INDEX", "an object's part is not in the manifest");
    result.v1.storedObjectsByName.emplace(name, object);
    result.partByObjectName.emplace(name,
      NativeModelObjectPartBinding{entry.part->partId, digest->second});
  }
  for (const auto& part : manifest.parts)
    result.rootWireDigestByPartId.emplace(part.partId, part.rootWireDigest);
  nativeValidateModelObjectKeyIndexV2(result);
  return result;
}

void
nativeAddIndexSelectionToLease(const NativeStoredModelMultiObjectIndex& index,
                               const std::vector<NativeStoredModelIndexSelection>& selection,
                               NativeStoredModelObjectKeyLease& lease)
{
  for (const auto& item : selection) {
    const auto& entry = index.lookup(item.name);
    if (entry.part->partId != item.partId)
      fail("DI_STORED_MODEL_KEY_INDEX", "the selection disagrees with the owning part");
    const auto& object = entry.part->catalog.objects().at(entry.objectId);
    const auto key = nativeStoredModelObjectKey(entry.part->handle.masterKey,
                                                entry.part->handle.producer, item.name);
    lease.add(object, key);
  }
}

NativeStoredModelManifestPublication
nativePublishStoredModelManifest(ndn::KeyChain& keyChain, const ndn::Name& producer,
                                 const ndn::Name& repository,
                                 const ndn::Name& publicationPrefix,
                                 const NativeStoredModelManifest& manifest,
                                 const NativeStoredModelPacketIo& io,
                                 const std::filesystem::path* preparationState)
{
  const auto wire = nativeEncodeStoredModelManifest(manifest);
  if (wire.size() > STORED_MODEL_MANIFEST_OBJECT_MAX_BYTES)
    fail("DI_STORED_MANIFEST_OVERSIZED", "manifest object exceeds the byte limit");

  const std::string catalogPayload =
    nativeCanonicalJson(NativeJson{{"schema", "ndnsf-di-meta-catalog-v1"}});
  std::size_t emitted = 0;
  const auto nextObject = [&] () -> std::optional<NativeStoredModelInput> {
    if (emitted == 0) {
      ++emitted;
      NativeStoredModelInput input;
      input.id = STORED_MODEL_MANIFEST_CATALOG_ID;
      input.plaintext.assign(catalogPayload.begin(), catalogPayload.end());
      return input;
    }
    if (emitted == 1) {
      ++emitted;
      NativeStoredModelInput input;
      input.id = STORED_MODEL_MANIFEST_OBJECT_ID;
      input.plaintext.assign(wire.begin(), wire.end());
      return input;
    }
    return std::nullopt;
  };

  NativeStoredModelManifestPublication result;
  result.manifest = manifest;
  result.manifestDigest = nativeStoredModelManifestDigest(manifest);
  if (preparationState != nullptr) {
    result.publication = nativePublishStoredModel(
      keyChain, producer, repository, publicationPrefix, manifest.modelDigest,
      STORED_MODEL_MANIFEST_CATALOG_ID, STORED_MODEL_MANIFEST_OBJECT_ID, nextObject, io,
      *preparationState);
  }
  else {
    result.publication = nativePublishStoredModel(
      keyChain, producer, repository, publicationPrefix, manifest.modelDigest,
      STORED_MODEL_MANIFEST_CATALOG_ID, STORED_MODEL_MANIFEST_OBJECT_ID, nextObject, io);
  }
  if (result.publication.objectCount != 2)
    fail("DI_STORED_MANIFEST_PART_SHAPE", "meta part must carry catalog and manifest objects");
  // A READY checkpoint hit does not consume the source callback; every fresh
  // publication must have emitted exactly the two meta objects.
  if (emitted != 0 && emitted != 2)
    fail("DI_STORED_MANIFEST_PART_SHAPE", "meta part publication did not consume the manifest");
  return result;
}

bool
nativeIsStoredPreparedModelMeta(const NativeStoredModelCatalog& catalog)
{
  const auto& objects = catalog.objects();
  return catalog.manifestId() == STORED_MODEL_MANIFEST_OBJECT_ID &&
         catalog.catalogId().size() == 72 && catalog.catalogId().compare(0, 8, "catalog-") == 0 &&
         objects.size() == 6 + objects.count("tokenizer") &&
         objects.count(catalog.catalogId()) == 1 &&
         objects.count(STORED_MODEL_MANIFEST_OBJECT_ID) == 1 &&
         objects.count("business-root") == 1 && objects.count("prepared-metadata") == 1 &&
         objects.count("material-manifest") == 1 && objects.count("material-receipt") == 1;
}

namespace {

NativeStoredModelManifest
decodeStoredModelManifest(const NativeStoredModelHandle& handle,
                          const NativeStoredModelCatalog& catalog,
                          const NativeStoredModelPacketIo& io)
{
  const auto& objects = catalog.objects();
  const auto found = objects.find(STORED_MODEL_MANIFEST_OBJECT_ID);
  if (found == objects.end())
    fail("DI_STORED_MANIFEST_OBJECT_MISSING", "meta part has no manifest object");
  const bool manifestOnly = objects.size() == 2 &&
                            objects.count(STORED_MODEL_MANIFEST_CATALOG_ID) == 1 &&
                            catalog.catalogId() == STORED_MODEL_MANIFEST_CATALOG_ID &&
                            catalog.manifestId() == STORED_MODEL_MANIFEST_OBJECT_ID;
  if (!manifestOnly && !nativeIsStoredPreparedModelMeta(catalog))
    fail("DI_STORED_MANIFEST_PART_SHAPE",
         "meta part has an invalid metadata object inventory");
  if (found->second.object.plaintextBytes > STORED_MODEL_MANIFEST_OBJECT_MAX_BYTES)
    fail("DI_STORED_MANIFEST_OVERSIZED", "manifest object exceeds the byte limit");
  const auto plaintext =
    nativeReadStoredModelObject(handle, catalog, STORED_MODEL_MANIFEST_OBJECT_ID, io);
  const std::string wire(plaintext.begin(), plaintext.end());
  return nativeDecodeStoredModelManifest(wire, STORED_MODEL_MANIFEST_OBJECT_MAX_BYTES);
}

/** Check a private v2 handle's parts against the authenticated meta manifest.
 *  A v1 handle (no parts) keeps the single-publication behavior. */
void
validateHandlePartsAgainstManifest(const NativeStoredModelHandle& handle,
                                   const NativeStoredModelManifest& manifest)
{
  if (handle.parts.empty())
    return;
  if (handle.parts.size() != manifest.parts.size())
    fail("DI_STORED_MANIFEST_HANDLE_PARTS", "handle part count differs from the manifest");
  std::map<std::string, const NativeStoredModelPartReference*> byId;
  for (const auto& part : handle.parts)
    byId.emplace(part.partId, &part);
  for (const auto& part : manifest.parts) {
    const auto found = byId.find(part.partId);
    if (found == byId.end())
      fail("DI_STORED_MANIFEST_HANDLE_PARTS",
           "handle has no part '" + part.partId + "' declared by the manifest");
    if (found->second->publication.repository != handle.repository ||
        found->second->publication.rootName != part.root ||
        found->second->publication.rootWireDigest != part.rootWireDigest)
      fail("DI_STORED_MANIFEST_HANDLE_PARTS",
           "handle part '" + part.partId + "' differs from the admitted root or Repo");
  }
}

} // namespace

NativeStoredModelManifest
nativeLoadStoredModelManifest(const NativeStoredModelHandle& handle,
                             const NativeStoredModelCatalog& catalog,
                             const NativeStoredModelPacketIo& io)
{
  const auto& meta = catalog.publication();
  if (meta.rootName != handle.rootName || meta.rootWireDigest != handle.rootWireDigest ||
      meta.producer != handle.producer || meta.repository != handle.repository)
    fail("DI_STORED_METADATA_ROOT_MISMATCH", "meta index differs from the private handle");
  auto manifest = decodeStoredModelManifest(handle, catalog, io);
  if (manifest.modelDigest != catalog.modelDigest())
    fail("DI_STORED_METADATA_MODEL_DIGEST_MISMATCH",
         "manifest model digest differs from the authenticated meta catalog");
  validateHandlePartsAgainstManifest(handle, manifest);
  return manifest;
}

NativeStoredModelManifest
nativeLoadStoredModelManifest(const NativeStoredModelHandle& handle,
                              const NativeStoredModelPacketIo& io)
{
  const auto catalog = nativeLoadStoredModelCatalog(handle, io);
  return nativeLoadStoredModelManifest(handle, catalog, io);
}

NativeStoredPreparedModelMetadata
nativeOpenStoredModelMetadata(const NativeStoredModelHandle& handle,
                              const NativeStoredModelPacketIo& io)
{
  NativeStoredPreparedModelMetadata metadata;
  // Wrap the read port so the reopen trace is exactly what this call fetched.
  NativeStoredModelPacketIo traced = io;
  const auto fetch = io.fetch;
  traced.fetch = [&metadata, fetch] (const std::vector<ndn::Name>& names) {
    auto wires = fetch(names);
    for (const auto& wire : wires) {
      metadata.readWireBytes += wire.size();
      try {
        const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(
          wire.data(), wire.size()))};
        metadata.readObjectNames.push_back(
          packet.getName().toUri(ndn::name::UriFormat::DEFAULT));
      }
      catch (const std::exception&) {
        fail("DI_STORED_METADATA_TRACE_INVALID", "fetched wire is not a Data packet");
      }
    }
    return wires;
  };
  const auto catalog = nativeLoadStoredModelCatalog(handle, traced);
  metadata.manifest = nativeLoadStoredModelManifest(handle, catalog, traced);
  metadata.manifestDigest = nativeStoredModelManifestDigest(metadata.manifest);
  metadata.modelDigest = catalog.modelDigest();
  metadata.rootName = catalog.publication().rootName;
  metadata.rootWireDigest = catalog.publication().rootWireDigest;
  return metadata;
}

} // namespace ndnsf::di
