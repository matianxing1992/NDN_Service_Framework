#include "NDNSF-DistributedInference/cpp/ndnsf-di/gguf-capture-blocks.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"

#include <openssl/sha.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {
namespace {

constexpr std::uint64_t MAX_WRITER_LIMIT = 256ULL << 20;
constexpr std::size_t MAX_HEADER_JSON_BYTES = 2U << 20;
constexpr std::size_t MAX_TENSORS = 256;
constexpr std::size_t MAX_TENSOR_NAME_BYTES = 1024;
constexpr std::size_t MAX_TENSOR_ROWS = 512;
constexpr std::size_t MAX_CHUNK_ROWS = 32;
constexpr std::size_t MAX_CHUNK_BYTES = 4U << 20;
constexpr std::size_t ELEMENT_BYTES = 4;
static_assert(sizeof(float) == ELEMENT_BYTES && std::numeric_limits<float>::is_iec559);
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "GGUF blocks require little endian");
constexpr std::size_t HEADER_PREFIX_BYTES = 8 + 4 + SHA256_DIGEST_LENGTH;
constexpr std::size_t JSON_DEPTH_LIMIT = 64;

constexpr std::array<char, 8> MAGIC{{'N', 'D', 'N', 'G', 'C', 'A', 'P', '1'}};

struct CaptureChunk
{
  std::uint64_t row = 0;
  std::uint64_t rows = 0;
  std::uint64_t offset = 0;
  std::string sha256;
};

struct CaptureTensor
{
  std::string name;
  std::string dtype;
  std::vector<std::int64_t> shape;
  std::uint64_t rows = 0;
  std::uint64_t rowBytes = 0;
  std::vector<CaptureChunk> chunks;
};

struct ShapeInfo
{
  std::uint64_t rows = 0;
  std::uint64_t rowBytes = 0;
  std::uint64_t rawBytes = 0;
};

class Fd
{
public:
  explicit Fd(int fd = -1) noexcept
    : m_fd(fd)
  {
  }

  ~Fd()
  {
    reset();
  }

  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;

  Fd(Fd&& other) noexcept
    : m_fd(other.m_fd)
  {
    other.m_fd = -1;
  }

  int
  get() const noexcept
  {
    return m_fd;
  }

  void
  reset(int fd = -1) noexcept
  {
    if (m_fd >= 0)
      ::close(m_fd);
    m_fd = fd;
  }

private:
  int m_fd;
};

void
writeAll(int fd, const void* data, std::size_t bytes)
{
  const auto* bytesData = static_cast<const std::uint8_t*>(data);
  std::size_t offset = 0;
  while (offset < bytes) {
    const auto written = ::write(fd, bytesData + offset, bytes - offset);
    if (written < 0 && errno == EINTR)
      continue;
    if (written <= 0)
      throw std::runtime_error("GGUF capture write failed");
    offset += static_cast<std::size_t>(written);
  }
}

void
readExact(int fd, void* data, std::size_t bytes, std::uint64_t offset)
{
  auto* bytesData = static_cast<std::uint8_t*>(data);
  std::size_t done = 0;
  while (done < bytes) {
    const auto count = ::pread(fd, bytesData + done, bytes - done,
                               static_cast<off_t>(offset + done));
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      throw std::runtime_error("GGUF capture read failed");
    done += static_cast<std::size_t>(count);
  }
}

std::uint32_t
readLe32(const std::uint8_t* data)
{
  return static_cast<std::uint32_t>(data[0]) |
    (static_cast<std::uint32_t>(data[1]) << 8) |
    (static_cast<std::uint32_t>(data[2]) << 16) |
    (static_cast<std::uint32_t>(data[3]) << 24);
}

std::array<std::uint8_t, 4>
le32(std::uint32_t value)
{
  return {{static_cast<std::uint8_t>(value),
           static_cast<std::uint8_t>(value >> 8),
           static_cast<std::uint8_t>(value >> 16),
           static_cast<std::uint8_t>(value >> 24)}};
}

std::array<unsigned char, SHA256_DIGEST_LENGTH>
sha256(const void* data, std::size_t bytes)
{
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  if (SHA256(static_cast<const unsigned char*>(data), bytes, digest.data()) == nullptr)
    throw std::runtime_error("GGUF capture digest failed");
  return digest;
}

std::string
sha256Hex(const void* data, std::size_t bytes)
{
  static constexpr char HEX[] = "0123456789abcdef";
  const auto digest = sha256(data, bytes);
  std::string result;
  result.reserve(2 * digest.size());
  for (const auto byte : digest) {
    result.push_back(HEX[byte >> 4]);
    result.push_back(HEX[byte & 0x0f]);
  }
  return result;
}

bool
isLowerHexDigest(const std::string& value)
{
  if (value.size() != 2 * SHA256_DIGEST_LENGTH)
    return false;
  return std::all_of(value.begin(), value.end(), [] (char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

void
validatePayload(const std::uint8_t* data, std::size_t bytes, const std::string& dtype)
{
  if (bytes % ELEMENT_BYTES != 0)
    throw std::runtime_error("GGUF capture payload is not whole elements");
  const bool floating = dtype == "float32";
  for (std::size_t offset = 0; offset < bytes; offset += ELEMENT_BYTES) {
    const auto bits = readLe32(data + offset);
    if (floating) {
      float value = 0;
      std::memcpy(&value, &bits, sizeof(value));
      if (!std::isfinite(value))
        throw std::runtime_error("GGUF capture float32 value is not finite");
    }
    else if ((bits & 0x80000000U) != 0) {
      throw std::runtime_error("GGUF capture int32 value is negative");
    }
  }
}

void
requireTensorName(const std::string& name)
{
  if (name.empty() || name.size() > MAX_TENSOR_NAME_BYTES)
    throw std::invalid_argument("GGUF capture tensor name invalid");
}

void
requireDtype(const std::string& dtype)
{
  if (dtype != "float32" && dtype != "int32")
    throw std::invalid_argument("GGUF capture dtype invalid");
}

ShapeInfo
checkedShape(const std::vector<std::int64_t>& shape)
{
  if (shape.size() != 2 && shape.size() != 3)
    throw std::invalid_argument("GGUF capture shape rank must be 2 or 3");
  if (shape[0] < 1 || shape[0] > static_cast<std::int64_t>(MAX_TENSOR_ROWS))
    throw std::invalid_argument("GGUF capture tensor rows invalid");

  std::uint64_t rowElements = 1;
  const auto maxElements = MAX_CHUNK_BYTES / ELEMENT_BYTES;
  for (std::size_t index = 1; index < shape.size(); ++index) {
    if (shape[index] <= 0)
      throw std::invalid_argument("GGUF capture shape dimension must be positive");
    const auto dimension = static_cast<std::uint64_t>(shape[index]);
    if (dimension > maxElements / rowElements)
      throw std::invalid_argument("GGUF capture row exceeds 4 MiB");
    rowElements *= dimension;
  }
  const auto rowBytes = rowElements * ELEMENT_BYTES;
  if (rowBytes == 0 || rowBytes > MAX_CHUNK_BYTES)
    throw std::invalid_argument("GGUF capture row exceeds 4 MiB");
  return {static_cast<std::uint64_t>(shape[0]), rowBytes,
          static_cast<std::uint64_t>(shape[0]) * rowBytes};
}

std::uint64_t
chunkRowsFor(std::uint64_t rowBytes)
{
  if (rowBytes == 0 || rowBytes > MAX_CHUNK_BYTES)
    throw std::invalid_argument("GGUF capture row size invalid");
  return std::min<std::uint64_t>(MAX_CHUNK_ROWS, MAX_CHUNK_BYTES / rowBytes);
}

Fd
openAnonymousTemporary()
{
  const auto directory = std::filesystem::temp_directory_path();
  const auto templatePath = (directory / "ndnsf-gguf-capture-XXXXXX").string();
  std::vector<char> name(templatePath.begin(), templatePath.end());
  name.push_back('\0');

  Fd file(::mkostemp(name.data(), O_CLOEXEC));
  if (file.get() < 0)
    throw std::runtime_error("GGUF capture temporary file creation failed");

  // Unlink before writing so no visible name or partial capture remains.
  if (::unlink(name.data()) != 0)
    throw std::runtime_error("GGUF capture temporary file unlink failed");
  if (::fchmod(file.get(), S_IRUSR | S_IWUSR) != 0)
    throw std::runtime_error("GGUF capture temporary file setup failed");

  struct stat status{};
  if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
      status.st_uid != ::geteuid() || status.st_nlink != 0)
    throw std::runtime_error("GGUF capture temporary file identity invalid");
  return file;
}

std::int64_t
strictPositiveInteger(const NativeJson& value)
{
  if (!value.is_number_integer())
    throw std::runtime_error("GGUF capture shape value is not an integer");
  std::int64_t result = 0;
  if (value.is_number_unsigned()) {
    const auto raw = value.get<std::uint64_t>();
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      throw std::runtime_error("GGUF capture shape value is too large");
    result = static_cast<std::int64_t>(raw);
  }
  else {
    result = value.get<std::int64_t>();
  }
  if (result <= 0)
    throw std::runtime_error("GGUF capture shape dimension must be positive");
  return result;
}

std::uint64_t
strictUnsignedInteger(const NativeJson& value)
{
  if (!value.is_number_integer())
    throw std::runtime_error("GGUF capture manifest value is not an integer");
  if (value.is_number_unsigned())
    return value.get<std::uint64_t>();
  const auto result = value.get<std::int64_t>();
  if (result < 0)
    throw std::runtime_error("GGUF capture manifest value is negative");
  return static_cast<std::uint64_t>(result);
}

std::string
strictString(const NativeJson& value)
{
  if (!value.is_string())
    throw std::runtime_error("GGUF capture manifest value is not a string");
  return value.get<std::string>();
}

void
requireFiniteNumbers(const NativeJson& value)
{
  if (value.is_number_float()) {
    if (!std::isfinite(value.get<double>()))
      throw std::runtime_error("GGUF capture JSON number is not finite");
  }
  else if (value.is_array()) {
    for (const auto& item : value)
      requireFiniteNumbers(item);
  }
  else if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it)
      requireFiniteNumbers(it.value());
  }
}

std::vector<std::int64_t>
parseShape(const NativeJson& value)
{
  if (!value.is_array() || (value.size() != 2 && value.size() != 3))
    throw std::runtime_error("GGUF capture shape rank must be 2 or 3");
  std::vector<std::int64_t> shape;
  shape.reserve(value.size());
  for (const auto& dimension : value)
    shape.push_back(strictPositiveInteger(dimension));
  return shape;
}

CaptureTensor
parseTensor(const NativeJson& value, std::uint64_t& payloadOffset)
{
  try {
    if (!value.is_object() || value.size() != 4 ||
        value.find("name") == value.end() || value.find("dtype") == value.end() ||
        value.find("shape") == value.end() || value.find("chunks") == value.end())
      throw std::runtime_error("GGUF capture tensor entry malformed");

    CaptureTensor tensor;
    tensor.name = strictString(value.at("name"));
    requireTensorName(tensor.name);
    tensor.dtype = strictString(value.at("dtype"));
    requireDtype(tensor.dtype);
    tensor.shape = parseShape(value.at("shape"));
    const auto shapeInfo = checkedShape(tensor.shape);
    tensor.rows = shapeInfo.rows;
    tensor.rowBytes = shapeInfo.rowBytes;

    const auto& chunks = value.at("chunks");
    if (!chunks.is_array() || chunks.empty())
      throw std::runtime_error("GGUF capture chunk list malformed");
    const auto canonicalRows = chunkRowsFor(tensor.rowBytes);
    std::uint64_t expectedRow = 0;
    for (std::size_t index = 0; index < chunks.size(); ++index) {
      const auto& entry = chunks.at(index);
      if (!entry.is_object() || entry.size() != 3 ||
          entry.find("row") == entry.end() || entry.find("rows") == entry.end() ||
          entry.find("sha256") == entry.end())
        throw std::runtime_error("GGUF capture chunk entry malformed");
      const auto row = strictUnsignedInteger(entry.at("row"));
      const auto rows = strictUnsignedInteger(entry.at("rows"));
      const auto digest = strictString(entry.at("sha256"));
      if (expectedRow >= tensor.rows || row != expectedRow ||
          rows != std::min(canonicalRows, tensor.rows - expectedRow))
        throw std::runtime_error("GGUF capture chunking is not canonical");
      if (!isLowerHexDigest(digest))
        throw std::runtime_error("GGUF capture chunk digest malformed");

      CaptureChunk chunk;
      chunk.row = row;
      chunk.rows = rows;
      chunk.offset = payloadOffset;
      chunk.sha256 = digest;
      payloadOffset += rows * tensor.rowBytes;
      expectedRow += rows;
      tensor.chunks.push_back(std::move(chunk));
    }
    if (expectedRow != tensor.rows)
      throw std::runtime_error("GGUF capture chunk rows do not cover the tensor");
    return tensor;
  }
  catch (const std::invalid_argument& error) {
    throw std::runtime_error(std::string("GGUF capture tensor entry invalid: ") +
                             error.what());
  }
}

void
readChunk(const Fd& file, const CaptureChunk& chunk, std::size_t rowBytes,
          std::vector<std::uint8_t>& scratch)
{
  scratch.resize(chunk.rows * rowBytes);
  readExact(file.get(), scratch.data(), scratch.size(), chunk.offset);
  if (sha256Hex(scratch.data(), scratch.size()) != chunk.sha256)
    throw std::runtime_error("GGUF capture chunk digest mismatch");
}

} // namespace

struct GgufBlockWriter::Impl
{
  explicit
  Impl(std::uint64_t maximum)
    : limit(maximum)
    , file(openAnonymousTemporary())
  {
  }

  std::uint64_t limit;
  Fd file;
  std::uint64_t rawBytes = 0;
  bool poisoned = false;
  std::vector<CaptureTensor> tensors;
  std::vector<std::uint8_t> scratch;
};

GgufBlockWriter::GgufBlockWriter(std::uint64_t limit)
{
  if (limit == 0 || limit > MAX_WRITER_LIMIT)
    throw std::invalid_argument("GGUF capture limit must be 1..256 MiB");
  m_impl = std::make_unique<Impl>(limit);
}

GgufBlockWriter::~GgufBlockWriter() = default;

void
GgufBlockWriter::append(
  const std::string& name, const std::string& dtype,
  const std::vector<std::int64_t>& shape,
  const std::function<void(std::size_t first, std::size_t rows, void* dst,
                           std::size_t bytes)>& fill)
{
  auto& impl = *m_impl;
  if (impl.poisoned)
    throw std::runtime_error("GGUF capture writer is poisoned");
  try {
    requireTensorName(name);
    requireDtype(dtype);
    if (!fill)
      throw std::invalid_argument("GGUF capture fill callback missing");
    if (impl.tensors.size() >= MAX_TENSORS)
      throw std::invalid_argument("GGUF capture tensor count exceeds 256");
    for (const auto& tensor : impl.tensors) {
      if (tensor.name == name)
        throw std::invalid_argument("GGUF capture tensor name is duplicated");
    }
    const auto shapeInfo = checkedShape(shape);
    if (shapeInfo.rawBytes > impl.limit - impl.rawBytes)
      throw std::invalid_argument("GGUF capture raw bytes exceed limit");

    CaptureTensor tensor;
    tensor.name = name;
    tensor.dtype = dtype;
    tensor.shape = shape;
    tensor.rows = shapeInfo.rows;
    tensor.rowBytes = shapeInfo.rowBytes;
    const auto chunkRows = chunkRowsFor(shapeInfo.rowBytes);
    for (std::uint64_t first = 0; first < shapeInfo.rows; first += chunkRows) {
      const auto rows = std::min<std::uint64_t>(chunkRows, shapeInfo.rows - first);
      const auto bytes = static_cast<std::size_t>(rows * shapeInfo.rowBytes);
      if (impl.scratch.capacity() < bytes)
        impl.scratch.reserve(bytes);
      impl.scratch.resize(bytes);
      // An omitted element must fail validation, even if a previous block filled it.
      std::fill(impl.scratch.begin(), impl.scratch.end(), 0xff);
      fill(static_cast<std::size_t>(first), static_cast<std::size_t>(rows),
           impl.scratch.data(), bytes);
      validatePayload(impl.scratch.data(), bytes, dtype);

      CaptureChunk chunk;
      chunk.row = first;
      chunk.rows = rows;
      chunk.sha256 = sha256Hex(impl.scratch.data(), bytes);
      writeAll(impl.file.get(), impl.scratch.data(), bytes);
      tensor.chunks.push_back(std::move(chunk));
    }
    impl.rawBytes += shapeInfo.rawBytes;
    impl.tensors.push_back(std::move(tensor));
  }
  catch (...) {
    impl.poisoned = true;
    throw;
  }
}

void
GgufBlockWriter::appendBytes(
  const std::string& name, const std::string& dtype,
  const std::vector<std::int64_t>& shape, const void* data, std::size_t bytes)
{
  auto& impl = *m_impl;
  if (impl.poisoned)
    throw std::runtime_error("GGUF capture writer is poisoned");
  try {
    const auto shapeInfo = checkedShape(shape);
    if (shapeInfo.rawBytes != bytes)
      throw std::invalid_argument("GGUF capture byte count does not match shape");
    if (data == nullptr)
      throw std::invalid_argument("GGUF capture byte data missing");
    const auto* source = static_cast<const std::uint8_t*>(data);
    const auto rowBytes = shapeInfo.rowBytes;
    append(name, dtype, shape, [source, rowBytes] (std::size_t first, std::size_t,
                                                  void* destination, std::size_t count) {
      std::memcpy(destination, source + first * rowBytes, count);
    });
  }
  catch (...) {
    impl.poisoned = true;
    throw;
  }
}

std::uint64_t
GgufBlockWriter::publish(const std::filesystem::path& destination,
                         const NativeJson& document,
                         std::uint64_t remaining) const
{
  const auto& impl = *m_impl;
  if (impl.poisoned)
    throw std::runtime_error("GGUF capture writer is poisoned");
  if (impl.tensors.empty())
    throw std::runtime_error("GGUF capture has no tensors");
  if (!document.is_object())
    throw std::invalid_argument("GGUF capture document must be an object");

  NativeJson tensors = NativeJson::array();
  for (const auto& tensor : impl.tensors) {
    NativeJson entry;
    entry["name"] = tensor.name;
    entry["dtype"] = tensor.dtype;
    entry["shape"] = tensor.shape;
    NativeJson chunks = NativeJson::array();
    for (const auto& chunk : tensor.chunks) {
      NativeJson record;
      record["row"] = chunk.row;
      record["rows"] = chunk.rows;
      record["sha256"] = chunk.sha256;
      chunks.push_back(std::move(record));
    }
    entry["chunks"] = std::move(chunks);
    tensors.push_back(std::move(entry));
  }
  NativeJson header;
  header["document"] = document;
  header["tensors"] = std::move(tensors);
  const auto json = nativeCanonicalJson(header);
  if (json.size() > MAX_HEADER_JSON_BYTES)
    throw std::runtime_error("GGUF capture header exceeds 2 MiB");

  const auto headerBytes = HEADER_PREFIX_BYTES + json.size();
  if (impl.rawBytes > impl.limit || headerBytes > impl.limit - impl.rawBytes)
    throw std::runtime_error("GGUF capture encoded bytes exceed limit");
  const auto totalBytes = static_cast<std::uint64_t>(headerBytes) + impl.rawBytes;
  if (totalBytes > remaining)
    throw std::runtime_error("GGUF capture encoded bytes exceed remaining budget");

  struct stat sourceStatus{};
  if (::fstat(impl.file.get(), &sourceStatus) != 0 ||
      !S_ISREG(sourceStatus.st_mode) ||
      static_cast<std::uint64_t>(sourceStatus.st_size) != impl.rawBytes)
    throw std::runtime_error("GGUF capture temporary source changed");

  const auto digest = sha256(json.data(), json.size());
  const auto count = le32(static_cast<std::uint32_t>(json.size()));
  detail::writePrivateCheckpointFile(destination, {}, [&] (int fd) {
    const auto emit = [fd] (const void* data, std::size_t bytes) { writeAll(fd, data, bytes); };
    emit(MAGIC.data(), MAGIC.size());
    emit(count.data(), count.size());
    emit(digest.data(), digest.size());
    emit(json.data(), json.size());

    std::vector<std::uint8_t> buffer(1U << 20);
    std::uint64_t offset = 0;
    while (offset < impl.rawBytes) {
      const auto bytes = static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(), impl.rawBytes - offset));
      readExact(impl.file.get(), buffer.data(), bytes, offset);
      emit(buffer.data(), bytes);
      offset += bytes;
    }
  });
  return totalBytes;
}

struct GgufBlockReader::Impl
{
  explicit
  Impl(const std::filesystem::path& path);
  Fd file;
  std::uint64_t size = 0;
  NativeJson document;
  NativeJson tensorMetadata;
  std::vector<CaptureTensor> tensors;
};

GgufBlockReader::Impl::Impl(const std::filesystem::path& path)
{
  const int descriptor =
    ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (descriptor < 0)
    throw std::runtime_error("GGUF capture open failed");
  file.reset(descriptor);

  struct stat status{};
  if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode))
    throw std::runtime_error("GGUF capture is not a regular file");
  if (status.st_size < static_cast<off_t>(HEADER_PREFIX_BYTES))
    throw std::runtime_error("GGUF capture is truncated");
  size = static_cast<std::uint64_t>(status.st_size);
  if (size > MAX_WRITER_LIMIT)
    throw std::runtime_error("GGUF capture file exceeds 256 MiB");

  std::array<std::uint8_t, HEADER_PREFIX_BYTES> prefix{};
  readExact(file.get(), prefix.data(), prefix.size(), 0);
  if (std::memcmp(prefix.data(), MAGIC.data(), MAGIC.size()) != 0)
    throw std::runtime_error("GGUF capture magic invalid");

  const auto jsonBytes = readLe32(prefix.data() + MAGIC.size());
  if (jsonBytes == 0 || jsonBytes > MAX_HEADER_JSON_BYTES)
    throw std::runtime_error("GGUF capture header length invalid");
  const auto headerBytes = HEADER_PREFIX_BYTES + static_cast<std::uint64_t>(jsonBytes);
  if (headerBytes > size)
    throw std::runtime_error("GGUF capture header is truncated");

  std::string json(jsonBytes, '\0');
  readExact(file.get(), json.data(), json.size(), HEADER_PREFIX_BYTES);
  const auto expectedDigest = sha256(json.data(), json.size());
  if (std::memcmp(expectedDigest.data(),
                  prefix.data() + MAGIC.size() + sizeof(std::uint32_t),
                  expectedDigest.size()) != 0)
    throw std::runtime_error("GGUF capture header digest mismatch");

  NativeJson header;
  try {
    header = nativeParseJson(json, JSON_DEPTH_LIMIT);
  }
  catch (const std::invalid_argument& error) {
    throw std::runtime_error(std::string("GGUF capture header invalid: ") +
                             error.what());
  }
  requireFiniteNumbers(header);
  if (!header.is_object() || header.size() != 2 ||
      header.find("document") == header.end() ||
      header.find("tensors") == header.end())
    throw std::runtime_error("GGUF capture header malformed");
  if (!header.at("document").is_object())
    throw std::runtime_error("GGUF capture document malformed");
  const auto& entries = header.at("tensors");
  if (!entries.is_array() || entries.empty() || entries.size() > MAX_TENSORS)
    throw std::runtime_error("GGUF capture tensor list malformed");

  std::vector<CaptureTensor> parsed;
  parsed.reserve(entries.size());
  NativeJson metadata = NativeJson::object();
  std::uint64_t payloadOffset = headerBytes;
  for (const auto& entry : entries) {
    auto tensor = parseTensor(entry, payloadOffset);
    NativeJson summary{{"dtype", tensor.dtype}, {"shape", entry.at("shape")}};
    if (!metadata.emplace(tensor.name, std::move(summary)).second)
      throw std::runtime_error("GGUF capture tensor name is duplicated");
    parsed.push_back(std::move(tensor));
  }
  if (payloadOffset != size)
    throw std::runtime_error("GGUF capture payload length mismatch");

  // Verify every chunk on open, including tensors the caller never reads.
  std::vector<std::uint8_t> scratch;
  scratch.reserve(MAX_CHUNK_BYTES);
  for (const auto& tensor : parsed) {
    for (const auto& chunk : tensor.chunks) {
      readChunk(file, chunk, tensor.rowBytes, scratch);
      validatePayload(scratch.data(), scratch.size(), tensor.dtype);
    }
  }

  document = std::move(header.at("document"));
  tensorMetadata = std::move(metadata);
  tensors = std::move(parsed);
}

GgufBlockReader::GgufBlockReader(const std::filesystem::path& file)
  : m_impl(std::make_unique<Impl>(file))
{
}

GgufBlockReader::~GgufBlockReader() = default;

const NativeJson&
GgufBlockReader::document() const
{
  return m_impl->document;
}

const NativeJson&
GgufBlockReader::tensors() const
{
  return m_impl->tensorMetadata;
}

std::vector<std::uint8_t>
GgufBlockReader::readRows(const std::string& name, std::size_t first,
                          std::size_t rows) const
{
  const auto& impl = *m_impl;
  const CaptureTensor* tensor = nullptr;
  for (const auto& candidate : impl.tensors) {
    if (candidate.name == name) {
      tensor = &candidate;
      break;
    }
  }
  if (tensor == nullptr)
    throw std::invalid_argument("GGUF capture tensor not found");
  if (rows == 0 || first >= tensor->rows || rows > tensor->rows - first)
    throw std::out_of_range("GGUF capture row range is out of bounds");
  const auto outputBytes = static_cast<std::uint64_t>(rows) * tensor->rowBytes;
  if (outputBytes > MAX_CHUNK_BYTES)
    throw std::invalid_argument("GGUF capture read exceeds 4 MiB");

  const std::uint64_t begin = first;
  const std::uint64_t end = begin + rows;
  std::vector<std::uint8_t> output(static_cast<std::size_t>(outputBytes));
  std::vector<std::uint8_t> scratch;
  for (const auto& chunk : tensor->chunks) {
    const auto chunkEnd = chunk.row + chunk.rows;
    if (chunkEnd <= begin)
      continue;
    if (chunk.row >= end)
      break;

    readChunk(impl.file, chunk, tensor->rowBytes, scratch);
    const auto localBegin = std::max(begin, chunk.row) - chunk.row;
    const auto localEnd = std::min(end, chunkEnd) - chunk.row;
    const auto outputRow = chunk.row + localBegin - begin;
    std::memcpy(output.data() + static_cast<std::size_t>(outputRow * tensor->rowBytes),
                scratch.data() + static_cast<std::size_t>(localBegin * tensor->rowBytes),
                static_cast<std::size_t>((localEnd - localBegin) * tensor->rowBytes));
  }
  return output;
}

std::uint64_t
GgufBlockReader::size() const
{
  return m_impl->size;
}

} // namespace ndnsf::di
