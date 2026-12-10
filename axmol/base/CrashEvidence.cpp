#include "axmol/base/CrashEvidence.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#    include <fcntl.h>
#    include <io.h>
#    include <signal.h>
#    include <cwchar>
#    include "ntcvt/ntcvt.hpp"
#else
#    include <fcntl.h>
#    include <signal.h>
#    include <unistd.h>
#endif

namespace ax
{

using namespace std::string_view_literals;

namespace
{

constexpr char kLedgerHeaderMagic[8] = {'A', 'X', 'C', 'E', 'V', 'I', 'D', '1'};
constexpr char kRecordMagic[4]       = {'A', 'X', 'C', 'R'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint32_t kHeaderSize     = 64;

constexpr std::size_t kRecordMagicOffset          = 0;
constexpr std::size_t kRecordVersionOffset        = 4;
constexpr std::size_t kRecordSizeOffset           = 6;
constexpr std::size_t kRecordPayloadCapacityOffset = 10;
constexpr std::size_t kRecordSequenceOffset       = 14;
constexpr std::size_t kRecordTimestampOffset      = 22;
constexpr std::size_t kRecordTypeOffset           = 30;
constexpr std::size_t kRecordStageOffset          = 31;
constexpr std::size_t kRecordFlagsOffset          = 32;
constexpr std::size_t kRecordPayloadLengthOffset  = 34;
constexpr std::size_t kRecordPreviousMacOffset    = 42;
constexpr std::size_t kRecordPayloadOffset        = 74;

constexpr std::uint16_t kRecordFlagTruncated = 1;

constexpr std::uint32_t kMinPayloadCapacity = 64;
constexpr std::uint32_t kMaxPayloadCapacity = 2048;
constexpr std::uint32_t kMaxSlotCount       = 4096;

std::uint16_t readU16(const std::uint8_t* p)
{
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t readU32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t readU64(const std::uint8_t* p)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return value;
}

std::int64_t readI64(const std::uint8_t* p)
{
    const auto bits = readU64(p);
    std::int64_t value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::uint32_t readBigEndianU32(const std::uint8_t* p)
{
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

void writeU16(std::uint8_t* p, std::uint16_t value)
{
    p[0] = static_cast<std::uint8_t>(value & 0xFFu);
    p[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

void writeU32(std::uint8_t* p, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
}

void writeU64(std::uint8_t* p, std::uint64_t value)
{
    for (std::size_t i = 0; i < 8; ++i)
        p[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
}

void writeI64(std::uint8_t* p, std::int64_t value)
{
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    writeU64(p, bits);
}

std::int64_t currentTimeMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class Sha256
{
public:
    Sha256()
    {
        _state[0] = 0x6A09E667u;
        _state[1] = 0xBB67AE85u;
        _state[2] = 0x3C6EF372u;
        _state[3] = 0xA54FF53Au;
        _state[4] = 0x510E527Fu;
        _state[5] = 0x9B05688Cu;
        _state[6] = 0x1F83D9ABu;
        _state[7] = 0x5BE0CD19u;
    }

    void update(const std::uint8_t* data, std::size_t size)
    {
        _totalBytes += size;
        while (size > 0)
        {
            const std::size_t take = std::min(size, sizeof(_block) - _blockLength);
            std::memcpy(_block + _blockLength, data, take);
            _blockLength += take;
            data += take;
            size -= take;
            if (_blockLength == sizeof(_block))
            {
                compress(_block);
                _blockLength = 0;
            }
        }
    }

    void finalize(std::uint8_t output[32])
    {
        const std::uint64_t bitLength = _totalBytes * 8u;
        const std::uint8_t padding = 0x80u;
        update(&padding, 1);

        const std::uint8_t zero = 0;
        while (_blockLength != 56)
            update(&zero, 1);

        std::uint8_t lengthBytes[8]{};
        for (std::size_t i = 0; i < 8; ++i)
            lengthBytes[i] = static_cast<std::uint8_t>((bitLength >> (56 - 8 * i)) & 0xFFu);
        update(lengthBytes, sizeof(lengthBytes));

        for (std::size_t i = 0; i < 8; ++i)
        {
            output[i * 4 + 0] = static_cast<std::uint8_t>((_state[i] >> 24) & 0xFFu);
            output[i * 4 + 1] = static_cast<std::uint8_t>((_state[i] >> 16) & 0xFFu);
            output[i * 4 + 2] = static_cast<std::uint8_t>((_state[i] >> 8) & 0xFFu);
            output[i * 4 + 3] = static_cast<std::uint8_t>(_state[i] & 0xFFu);
        }
    }

private:
    static std::uint32_t rotateRight(std::uint32_t value, std::uint32_t amount)
    {
        return (value >> amount) | (value << (32 - amount));
    }

    void compress(const std::uint8_t* block)
    {
        static constexpr std::uint32_t kRoundConstants[64] = {
            0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u, 0x3956C25Bu, 0x59F111F1u,
            0x923F82A4u, 0xAB1C5ED5u, 0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
            0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u, 0xE49B69C1u, 0xEFBE4786u,
            0x0FC19DC6u, 0x240CA1CCu, 0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
            0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u, 0xC6E00BF3u, 0xD5A79147u,
            0x06CA6351u, 0x14292967u, 0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
            0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u, 0xA2BFE8A1u, 0xA81A664Bu,
            0xC24B8B70u, 0xC76C51A3u, 0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
            0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u, 0x391C0CB3u, 0x4ED8AA4Au,
            0x5B9CCA4Fu, 0x682E6FF3u, 0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
            0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u};

        std::uint32_t words[64]{};
        for (std::size_t i = 0; i < 16; ++i)
            words[i] = readBigEndianU32(block + i * 4);
        for (std::size_t i = 16; i < 64; ++i)
        {
            const std::uint32_t x = words[i - 2];
            const std::uint32_t y = words[i - 7];
            const std::uint32_t z = words[i - 15];
            const std::uint32_t w = words[i - 16];
            const std::uint32_t sigma1 = rotateRight(x, 17) ^ rotateRight(x, 19) ^ (x >> 10);
            const std::uint32_t sigma0 = rotateRight(z, 7) ^ rotateRight(z, 18) ^ (z >> 3);
            words[i] = sigma1 + y + sigma0 + w;
        }

        std::uint32_t a = _state[0];
        std::uint32_t b = _state[1];
        std::uint32_t c = _state[2];
        std::uint32_t d = _state[3];
        std::uint32_t e = _state[4];
        std::uint32_t f = _state[5];
        std::uint32_t g = _state[6];
        std::uint32_t h = _state[7];

        for (std::size_t i = 0; i < 64; ++i)
        {
            const std::uint32_t sum1 = rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25);
            const std::uint32_t choice = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = h + sum1 + choice + kRoundConstants[i] + words[i];
            const std::uint32_t sum0 = rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = sum0 + majority;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        _state[0] += a;
        _state[1] += b;
        _state[2] += c;
        _state[3] += d;
        _state[4] += e;
        _state[5] += f;
        _state[6] += g;
        _state[7] += h;
    }

    std::array<std::uint32_t, 8> _state{};
    std::uint8_t _block[64]{};
    std::size_t _blockLength = 0;
    std::uint64_t _totalBytes = 0;
};

void sha256Digest(const std::uint8_t* data, std::size_t size, std::uint8_t output[32])
{
    Sha256 hash;
    hash.update(data, size);
    hash.finalize(output);
}

void hmacSha256(const std::uint8_t* key,
                std::size_t keySize,
                const std::uint8_t* message,
                std::size_t messageSize,
                std::uint8_t output[32])
{
    std::uint8_t paddedKey[64]{};
    if (keySize <= sizeof(paddedKey))
    {
        if (keySize > 0)
            std::memcpy(paddedKey, key, keySize);
    }
    else
    {
        Sha256 keyHash;
        keyHash.update(key, keySize);
        keyHash.finalize(paddedKey);
    }

    std::uint8_t innerPad[64];
    std::uint8_t outerPad[64];
    for (std::size_t i = 0; i < 64; ++i)
    {
        innerPad[i] = static_cast<std::uint8_t>(paddedKey[i] ^ 0x36u);
        outerPad[i] = static_cast<std::uint8_t>(paddedKey[i] ^ 0x5Cu);
    }

    std::uint8_t innerDigest[32]{};
    Sha256 innerHash;
    innerHash.update(innerPad, sizeof(innerPad));
    innerHash.update(message, messageSize);
    innerHash.finalize(innerDigest);

    Sha256 outerHash;
    outerHash.update(outerPad, sizeof(outerPad));
    outerHash.update(innerDigest, sizeof(innerDigest));
    outerHash.finalize(output);
}

bool constantTimeEqual(const std::uint8_t* left, const std::uint8_t* right, std::size_t size)
{
    std::uint8_t difference = 0;
    for (std::size_t i = 0; i < size; ++i)
        difference |= static_cast<std::uint8_t>(left[i] ^ right[i]);
    return difference == 0;
}

std::array<std::uint8_t, 32> defaultSigningKey()
{
    static constexpr std::string_view kDomain = "axmol.crash-evidence.ledger.v1"sv;
    std::array<std::uint8_t, 32> key{};
    sha256Digest(reinterpret_cast<const std::uint8_t*>(kDomain.data()), kDomain.size(), key.data());
    return key;
}

std::uint32_t slotSizeForPayload(std::uint32_t payloadCapacity)
{
    return static_cast<std::uint32_t>(kRecordPayloadOffset + payloadCapacity + 32);
}

bool encodeFields(const CrashEvidenceFields& fields,
                  std::uint8_t* payload,
                  std::uint32_t capacity,
                  std::uint32_t& payloadLength,
                  std::uint16_t& flags)
{
    if (payload == nullptr || capacity < 8)
        return false;

    const std::array<std::string_view, 4> values = {
        fields.scene, fields.phase, fields.resource, fields.detail};
    std::uint16_t lengths[4] = {};
    std::size_t usedData = 0;
    flags = 0;
    const std::size_t dataBudget = capacity - 8;

    for (std::size_t i = 0; i < values.size(); ++i)
    {
        const std::size_t available = dataBudget - usedData;
        const std::size_t encoded = std::min(values[i].size(), available);
        lengths[i] = static_cast<std::uint16_t>(encoded);
        usedData += encoded;
        if (values[i].size() > encoded)
            flags |= kRecordFlagTruncated;
    }

    for (std::size_t i = 0; i < 4; ++i)
        writeU16(payload + i * 2, lengths[i]);

    std::size_t offset = 8;
    for (std::size_t i = 0; i < 4; ++i)
    {
        if (lengths[i] != 0)
            std::memcpy(payload + offset, values[i].data(), lengths[i]);
        offset += lengths[i];
    }

    payloadLength = static_cast<std::uint32_t>(offset);
    return true;
}

bool decodeFields(const std::uint8_t* payload,
                  std::uint32_t payloadLength,
                  std::uint32_t payloadCapacity,
                  CrashEvidenceEntry& entry)
{
    if (payload == nullptr || payloadLength < 8 || payloadLength > payloadCapacity)
        return false;

    std::uint16_t lengths[4]{};
    std::size_t total = 8;
    for (std::size_t i = 0; i < 4; ++i)
    {
        lengths[i] = readU16(payload + i * 2);
        total += lengths[i];
    }
    if (total != payloadLength)
        return false;

    std::string* destinations[4] = {&entry.scene, &entry.phase, &entry.resource, &entry.detail};
    std::size_t offset = 8;
    for (std::size_t i = 0; i < 4; ++i)
    {
        destinations[i]->assign(reinterpret_cast<const char*>(payload + offset), lengths[i]);
        offset += lengths[i];
    }
    return true;
}

bool flushFile(std::FILE* file)
{
    if (std::fflush(file) != 0)
        return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}

bool writeAllFd(int fd, const std::uint8_t* data, std::size_t size)
{
    std::size_t offset = 0;
    while (offset < size)
    {
#if defined(_WIN32)
        const int written = _write(fd, data + offset, static_cast<unsigned int>(size - offset));
        if (written < 0)
            return false;
        offset += static_cast<std::size_t>(written);
#else
        const ssize_t written = ::write(fd, data + offset, size - offset);
        if (written < 0)
        {
            if (errno == EINTR)
                continue;
            return false;
        }
        offset += static_cast<std::size_t>(written);
#endif
    }
    return true;
}

enum class FileOpenMode
{
    ReadWriteExisting,
    ReadWriteCreate,
    ReadOnly,
};

std::FILE* openPathFile(const std::string& path, FileOpenMode mode)
{
#if defined(_WIN32)
    const std::wstring widePath = ntcvt::from_chars(std::string_view{path});
    const wchar_t* fileMode =
        mode == FileOpenMode::ReadOnly ? L"rb"
        : mode == FileOpenMode::ReadWriteCreate ? L"wb+"
                                                : L"rb+";
    return _wfopen(widePath.c_str(), fileMode);
#else
    const char* fileMode = mode == FileOpenMode::ReadOnly ? "rb"
                           : mode == FileOpenMode::ReadWriteCreate ? "wb+"
                                                                   : "rb+";
    return std::fopen(path.c_str(), fileMode);
#endif
}

int removePath(const std::string& path)
{
#if defined(_WIN32)
    const std::wstring widePath = ntcvt::from_chars(std::string_view{path});
    return _wremove(widePath.c_str());
#else
    return std::remove(path.c_str());
#endif
}

int renamePath(const std::string& oldPath, const std::string& newPath)
{
#if defined(_WIN32)
    const std::wstring wideOld = ntcvt::from_chars(std::string_view{oldPath});
    const std::wstring wideNew = ntcvt::from_chars(std::string_view{newPath});
    return _wrename(wideOld.c_str(), wideNew.c_str());
#else
    return std::rename(oldPath.c_str(), newPath.c_str());
#endif
}

int openCrashMarkerFd(const std::string& path)
{
#if defined(_WIN32)
    const std::wstring widePath = ntcvt::from_chars(std::string_view{path});
    return _wopen(widePath.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IWRITE);
#else
    return ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
#endif
}

CrashEvidenceReport scanLedger(std::FILE* file, const std::vector<std::uint8_t>& signingKey)
{
    CrashEvidenceReport report;
    std::uint8_t header[kHeaderSize]{};
    if (std::fread(header, 1, kHeaderSize, file) != kHeaderSize)
    {
        report.error = "Crash evidence header is missing or unreadable";
        return report;
    }

    if (std::memcmp(header, kLedgerHeaderMagic, sizeof(kLedgerHeaderMagic)) != 0)
    {
        report.error = "Crash evidence header magic is invalid";
        return report;
    }

    const std::uint32_t version = readU32(header + 8);
    const std::uint32_t headerSize = readU32(header + 12);
    const std::uint32_t slotSize = readU32(header + 16);
    report.slotCount = readU32(header + 20);
    const std::uint32_t payloadCapacity = readU32(header + 24);

    if (version != kFormatVersion || headerSize != kHeaderSize || report.slotCount == 0 ||
        report.slotCount > kMaxSlotCount || payloadCapacity < kMinPayloadCapacity ||
        payloadCapacity > kMaxPayloadCapacity || slotSize != slotSizeForPayload(payloadCapacity))
    {
        report.error = "Crash evidence ledger geometry is unsupported";
        return report;
    }

    report.headerValid = true;
    const std::size_t macOffset = kRecordPayloadOffset + payloadCapacity;

    for (std::uint32_t slotIndex = 0; slotIndex < report.slotCount; ++slotIndex)
    {
        std::vector<std::uint8_t> slot(slotSize, 0);
        const std::uint64_t slotOffset =
            static_cast<std::uint64_t>(kHeaderSize) + static_cast<std::uint64_t>(slotIndex) * slotSize;
        if (std::fseek(file, static_cast<long>(slotOffset), SEEK_SET) != 0 ||
            std::fread(slot.data(), 1, slotSize, file) != slotSize)
        {
            report.invalidSlots.push_back(slotIndex);
            report.error = "Crash evidence slot read failed";
            continue;
        }

        bool allZero = true;
        for (std::uint8_t byte : slot)
        {
            if (byte != 0)
            {
                allZero = false;
                break;
            }
        }
        if (allZero)
            continue;

        if (std::memcmp(slot.data(), kRecordMagic, sizeof(kRecordMagic)) != 0 ||
            readU32(slot.data() + kRecordSizeOffset) != slotSize ||
            readU32(slot.data() + kRecordPayloadCapacityOffset) != payloadCapacity)
        {
            report.invalidSlots.push_back(slotIndex);
            continue;
        }

        std::array<std::uint8_t, 32> expectedMac{};
        hmacSha256(signingKey.data(), signingKey.size(), slot.data(), macOffset, expectedMac.data());
        if (!constantTimeEqual(expectedMac.data(), slot.data() + macOffset, 32))
        {
            report.invalidSlots.push_back(slotIndex);
            continue;
        }

        CrashEvidenceEntry entry;
        entry.sequence = readU64(slot.data() + kRecordSequenceOffset);
        entry.timestampMs = readI64(slot.data() + kRecordTimestampOffset);
        entry.type = static_cast<CrashRecordType>(slot[kRecordTypeOffset]);
        entry.stage = static_cast<CrashStage>(slot[kRecordStageOffset]);
        entry.flags = readU16(slot.data() + kRecordFlagsOffset);
        const std::uint32_t payloadLength = readU32(slot.data() + kRecordPayloadLengthOffset);
        if (!decodeFields(slot.data() + kRecordPayloadOffset, payloadLength, payloadCapacity, entry))
        {
            report.invalidSlots.push_back(slotIndex);
            continue;
        }

        std::memcpy(entry.previousMac.data(), slot.data() + kRecordPreviousMacOffset, 32);
        std::memcpy(entry.mac.data(), slot.data() + macOffset, 32);

        if (entry.sequence == 0 || (entry.sequence - 1) % report.slotCount != slotIndex)
        {
            report.invalidSlots.push_back(slotIndex);
            continue;
        }

        report.entries.push_back(std::move(entry));
        ++report.authenticated;
    }

    std::sort(report.entries.begin(), report.entries.end(),
              [](const CrashEvidenceEntry& left, const CrashEvidenceEntry& right) {
                  return left.sequence < right.sequence;
              });

    for (std::size_t i = 1; i < report.entries.size(); ++i)
    {
        const CrashEvidenceEntry& previous = report.entries[i - 1];
        const CrashEvidenceEntry& current = report.entries[i];
        const std::size_t physicalSlot = static_cast<std::size_t>((current.sequence - 1) % report.slotCount);
        if (current.sequence != previous.sequence + 1 ||
            !constantTimeEqual(current.previousMac.data(), previous.mac.data(), 32))
        {
            report.chainBrokenSlots.push_back(physicalSlot);
        }
        else
        {
            ++report.chainLinks;
        }
    }

    report.records = report.entries.size();
    if (!report.entries.empty())
        report.latestSequence = report.entries.back().sequence;
    report.intact = report.invalidSlots.empty() && report.chainBrokenSlots.empty();
    return report;
}

void copyFixedString(char* destination, std::size_t capacity, std::string_view source)
{
    if (capacity == 0)
        return;
    const std::size_t length = std::min(source.size(), capacity - 1);
    if (length > 0)
        std::memcpy(destination, source.data(), length);
    destination[length] = '\0';
}

std::size_t appendDecimal(char* buffer, std::size_t capacity, int value)
{
    char digits[16]{};
    int length = 0;
    int absolute = value < 0 ? -value : value;
    do
    {
        digits[length++] = static_cast<char>('0' + absolute % 10);
        absolute /= 10;
    } while (absolute > 0 && length < static_cast<int>(sizeof(digits)));

    std::size_t written = 0;
    if (value < 0 && written < capacity - 1)
        buffer[written++] = '-';
    while (length > 0 && written < capacity - 1)
        buffer[written++] = digits[--length];
    buffer[written] = '\0';
    return written;
}

}  // namespace

struct CrashEvidenceStore::Impl
{
    CrashEvidenceConfig config;
    std::vector<std::uint8_t> signingKey;
    std::FILE* file = nullptr;
    int crashMarkerFd = -1;
    std::recursive_mutex mutex;
    std::uint32_t slotSize = 0;
    std::uint64_t fileCapacity = 0;
    std::uint64_t nextSequence = 0;
    std::array<std::uint8_t, 32> lastMac{};
    std::string error;
};

CrashEvidenceStore::CrashEvidenceStore() : _impl(std::make_unique<Impl>()) {}

CrashEvidenceStore::~CrashEvidenceStore()
{
    close();
}

std::string CrashEvidenceStore::lastError() const
{
    std::lock_guard lock(_impl->mutex);
    return _impl->error;
}

std::uint64_t CrashEvidenceStore::fileCapacityBytes() const
{
    std::lock_guard lock(_impl->mutex);
    return _impl->fileCapacity;
}

bool CrashEvidenceStore::isOpen() const
{
    std::lock_guard lock(_impl->mutex);
    return _impl->file != nullptr;
}

void CrashEvidenceStore::close()
{
    std::lock_guard lock(_impl->mutex);
    if (_impl->file != nullptr)
    {
        std::fclose(_impl->file);
        _impl->file = nullptr;
    }
    if (_impl->crashMarkerFd >= 0)
    {
#if defined(_WIN32)
        _close(_impl->crashMarkerFd);
#else
        ::close(_impl->crashMarkerFd);
#endif
        _impl->crashMarkerFd = -1;
    }
}

bool CrashEvidenceStore::open(const CrashEvidenceConfig& config)
{
    auto& impl = *_impl;
    std::lock_guard lock(impl.mutex);
    close();

    impl.config = config;
    impl.error.clear();
    impl.nextSequence = 0;
    impl.lastMac.fill(0);

    if (config.path.empty())
    {
        impl.error = "Crash evidence path is empty";
        return false;
    }
    if (config.slotCount == 0 || config.slotCount > kMaxSlotCount ||
        config.payloadCapacity < kMinPayloadCapacity || config.payloadCapacity > kMaxPayloadCapacity)
    {
        impl.error = "Crash evidence capacity is outside supported bounds";
        return false;
    }

    if (config.signingKey != nullptr && config.signingKeySize > 0)
        impl.signingKey.assign(config.signingKey, config.signingKey + config.signingKeySize);
    else
    {
        const auto defaultKey = defaultSigningKey();
        impl.signingKey.assign(defaultKey.begin(), defaultKey.end());
    }

    impl.slotSize = slotSizeForPayload(config.payloadCapacity);
    impl.fileCapacity = static_cast<std::uint64_t>(kHeaderSize) +
                       static_cast<std::uint64_t>(config.slotCount) * impl.slotSize;

    std::FILE* file = openPathFile(config.path, FileOpenMode::ReadWriteExisting);
    const bool existing = file != nullptr;
    if (file == nullptr)
        file = openPathFile(config.path, FileOpenMode::ReadWriteCreate);
    if (file == nullptr)
    {
        impl.error = std::string("Cannot open crash evidence ledger: ") + std::strerror(errno);
        return false;
    }

    std::uint8_t header[kHeaderSize]{};
    if (existing)
    {
        if (std::fread(header, 1, kHeaderSize, file) != kHeaderSize ||
            std::memcmp(header, kLedgerHeaderMagic, sizeof(kLedgerHeaderMagic)) != 0 ||
            readU32(header + 8) != kFormatVersion || readU32(header + 12) != kHeaderSize ||
            readU32(header + 16) != impl.slotSize || readU32(header + 20) != config.slotCount ||
            readU32(header + 24) != config.payloadCapacity)
        {
            std::fclose(file);
            impl.error = "Existing crash evidence ledger header is invalid or uses different limits";
            return false;
        }
    }
    else
    {
        std::memcpy(header, kLedgerHeaderMagic, sizeof(kLedgerHeaderMagic));
        writeU32(header + 8, kFormatVersion);
        writeU32(header + 12, kHeaderSize);
        writeU32(header + 16, impl.slotSize);
        writeU32(header + 20, config.slotCount);
        writeU32(header + 24, config.payloadCapacity);
        writeI64(header + 32, currentTimeMs());
        if (std::fwrite(header, 1, kHeaderSize, file) != kHeaderSize ||
            std::fseek(file, static_cast<long>(impl.fileCapacity - 1), SEEK_SET) != 0 ||
            std::fputc(0, file) == EOF || std::fflush(file) != 0)
        {
            std::fclose(file);
            impl.error = "Cannot initialize bounded crash evidence ledger";
            return false;
        }
    }

    impl.file = file;
    std::rewind(file);
    CrashEvidenceReport initialReport = scanLedger(file, impl.signingKey);
    if (!initialReport.headerValid)
    {
        impl.error = initialReport.error;
        close();
        return false;
    }

    impl.nextSequence = initialReport.latestSequence;
    if (!initialReport.entries.empty())
    {
        const auto latest = std::max_element(initialReport.entries.begin(), initialReport.entries.end(),
                                              [](const CrashEvidenceEntry& left, const CrashEvidenceEntry& right) {
                                                  return left.sequence < right.sequence;
                                              });
        impl.lastMac = latest->mac;
    }

    const std::string markerPath = config.path + ".crash";
    if (std::FILE* markerFile = openPathFile(markerPath, FileOpenMode::ReadOnly); markerFile != nullptr)
    {
        std::vector<std::uint8_t> markerSlot(impl.slotSize, 0);
        const std::size_t markerRead = std::fread(markerSlot.data(), 1, markerSlot.size(), markerFile);
        std::fclose(markerFile);

        const std::size_t markerMacOffset = kRecordPayloadOffset + config.payloadCapacity;
        bool markerValid = markerRead == markerSlot.size() &&
                           std::memcmp(markerSlot.data(), kRecordMagic, sizeof(kRecordMagic)) == 0 &&
                           readU32(markerSlot.data() + kRecordSizeOffset) == impl.slotSize &&
                           readU32(markerSlot.data() + kRecordPayloadCapacityOffset) == config.payloadCapacity;
        if (markerValid)
        {
            std::array<std::uint8_t, 32> markerMac{};
            hmacSha256(impl.signingKey.data(), impl.signingKey.size(), markerSlot.data(), markerMacOffset,
                       markerMac.data());
            markerValid = constantTimeEqual(markerMac.data(), markerSlot.data() + markerMacOffset, 32);
        }

        if (markerValid)
        {
            CrashEvidenceEntry markerEntry;
            const std::uint32_t markerPayloadLength =
                readU32(markerSlot.data() + kRecordPayloadLengthOffset);
            if (decodeFields(markerSlot.data() + kRecordPayloadOffset, markerPayloadLength,
                             config.payloadCapacity, markerEntry))
            {
                append(CrashRecordType::Crash, CrashStage::Fault,
                       CrashEvidenceFields{markerEntry.scene, markerEntry.phase, markerEntry.resource,
                                           markerEntry.detail});
                removePath(markerPath);
            }
        }
        else
        {
            const std::string rejectedPath = markerPath + ".tampered";
            if (renamePath(markerPath, rejectedPath) != 0)
                impl.error = "Invalid crash marker could not be quarantined";
            else
                impl.error = "Tampered crash marker was rejected and quarantined";
        }
    }

    impl.crashMarkerFd = openCrashMarkerFd(markerPath);
    if (impl.crashMarkerFd < 0)
        impl.error = std::string("Cannot open crash marker file: ") + std::strerror(errno);

    return true;
}

std::uint64_t CrashEvidenceStore::append(CrashRecordType type,
                                         CrashStage stage,
                                         const CrashEvidenceFields& fields)
{
    auto& impl = *_impl;
    std::lock_guard lock(impl.mutex);
    if (impl.file == nullptr)
        return 0;

    std::vector<std::uint8_t> slot(impl.slotSize, 0);
    std::uint32_t payloadLength = 0;
    std::uint16_t flags = 0;
    if (!encodeFields(fields, slot.data() + kRecordPayloadOffset, impl.config.payloadCapacity,
                       payloadLength, flags))
    {
        impl.error = "Crash evidence payload encoding failed";
        return 0;
    }

    const std::uint64_t sequence = ++impl.nextSequence;
    std::memcpy(slot.data() + kRecordMagicOffset, kRecordMagic, sizeof(kRecordMagic));
    writeU16(slot.data() + kRecordVersionOffset, kFormatVersion);
    writeU32(slot.data() + kRecordSizeOffset, impl.slotSize);
    writeU32(slot.data() + kRecordPayloadCapacityOffset, impl.config.payloadCapacity);
    writeU64(slot.data() + kRecordSequenceOffset, sequence);
    writeI64(slot.data() + kRecordTimestampOffset, currentTimeMs());
    slot[kRecordTypeOffset] = static_cast<std::uint8_t>(type);
    slot[kRecordStageOffset] = static_cast<std::uint8_t>(stage);
    writeU16(slot.data() + kRecordFlagsOffset, flags);
    writeU32(slot.data() + kRecordPayloadLengthOffset, payloadLength);
    writeU32(slot.data() + 38, 0);
    std::memcpy(slot.data() + kRecordPreviousMacOffset, impl.lastMac.data(), 32);

    const std::size_t macOffset = kRecordPayloadOffset + impl.config.payloadCapacity;
    hmacSha256(impl.signingKey.data(), impl.signingKey.size(), slot.data(), macOffset,
                slot.data() + macOffset);
    impl.lastMac = std::array<std::uint8_t, 32>{};
    std::memcpy(impl.lastMac.data(), slot.data() + macOffset, 32);

    const std::uint32_t slotIndex = static_cast<std::uint32_t>((sequence - 1) % impl.config.slotCount);
    const std::uint64_t offset =
        static_cast<std::uint64_t>(kHeaderSize) + static_cast<std::uint64_t>(slotIndex) * impl.slotSize;
    if (std::fseek(impl.file, static_cast<long>(offset), SEEK_SET) != 0 ||
        std::fwrite(slot.data(), 1, slot.size(), impl.file) != slot.size())
    {
        impl.error = "Crash evidence slot write failed";
        return 0;
    }
    if (impl.config.fsyncEachRecord)
    {
        if (!flushFile(impl.file))
        {
            impl.error = "Crash evidence flush failed";
            return sequence;
        }
    }
    else if (std::fflush(impl.file) != 0)
    {
        impl.error = "Crash evidence flush failed";
        return sequence;
    }
    return sequence;
}

bool CrashEvidenceStore::flush()
{
    std::lock_guard lock(_impl->mutex);
    if (_impl->file == nullptr)
        return false;
    return flushFile(_impl->file);
}

bool CrashEvidenceStore::writeCrashMarker(int signalNumber,
                                         std::string_view reason,
                                         const CrashEvidenceFields& currentState)
{
    auto& impl = *_impl;
    if (impl.crashMarkerFd < 0 || impl.slotSize == 0)
        return false;

    if (impl.slotSize > kRecordPayloadOffset + kMaxPayloadCapacity + 32)
        return false;
    std::array<std::uint8_t, kRecordPayloadOffset + kMaxPayloadCapacity + 32> slot{};
    std::uint32_t payloadLength = 0;
    std::uint16_t flags = 0;
    CrashEvidenceFields markerFields = currentState;
    if (!encodeFields(markerFields, slot.data() + kRecordPayloadOffset, impl.config.payloadCapacity,
                      payloadLength, flags))
        return false;

    std::memcpy(slot.data() + kRecordMagicOffset, kRecordMagic, sizeof(kRecordMagic));
    writeU16(slot.data() + kRecordVersionOffset, kFormatVersion);
    writeU32(slot.data() + kRecordSizeOffset, impl.slotSize);
    writeU32(slot.data() + kRecordPayloadCapacityOffset, impl.config.payloadCapacity);
    writeU64(slot.data() + kRecordSequenceOffset, 0);
    writeI64(slot.data() + kRecordTimestampOffset, currentTimeMs());
    slot[kRecordTypeOffset] = static_cast<std::uint8_t>(CrashRecordType::Crash);
    slot[kRecordStageOffset] = static_cast<std::uint8_t>(CrashStage::Fault);
    writeU16(slot.data() + kRecordFlagsOffset, flags);
    writeU32(slot.data() + kRecordPayloadLengthOffset, payloadLength);
    writeU32(slot.data() + 38, static_cast<std::uint32_t>(signalNumber));
    const std::size_t macOffset = kRecordPayloadOffset + impl.config.payloadCapacity;
    hmacSha256(impl.signingKey.data(), impl.signingKey.size(), slot.data(), macOffset,
                slot.data() + macOffset);

#if defined(_WIN32)
    _lseek(impl.crashMarkerFd, 0, SEEK_SET);
#else
    (void)::lseek(impl.crashMarkerFd, 0, SEEK_SET);
#endif
    const bool written = writeAllFd(impl.crashMarkerFd, slot.data(), impl.slotSize);
#if !defined(_WIN32)
    if (written)
        (void)fsync(impl.crashMarkerFd);
#endif
    return written && !reason.empty();
}

CrashEvidenceReport CrashEvidenceStore::verify() const
{
    std::lock_guard lock(_impl->mutex);
    if (_impl->file == nullptr)
        return CrashEvidenceReport{};
    std::rewind(_impl->file);
    return scanLedger(_impl->file, _impl->signingKey);
}

CrashEvidenceReport CrashEvidenceStore::verifyFile(std::string_view path,
                                                  const std::uint8_t* signingKey,
                                                  std::size_t signingKeySize)
{
    std::vector<std::uint8_t> key;
    if (signingKey != nullptr && signingKeySize > 0)
        key.assign(signingKey, signingKey + signingKeySize);
    else
    {
        const auto defaultKey = defaultSigningKey();
        key.assign(defaultKey.begin(), defaultKey.end());
    }

    std::FILE* file = openPathFile(std::string(path), FileOpenMode::ReadOnly);
    if (file == nullptr)
    {
        CrashEvidenceReport report;
        report.error = std::string("Cannot open crash evidence ledger: ") + std::strerror(errno);
        return report;
    }
    CrashEvidenceReport report = scanLedger(file, key);
    std::fclose(file);
    return report;
}

struct CrashTracer::SignalContext
{
    std::atomic<std::uint64_t> revision{0};
    std::atomic<std::uint8_t> stage{static_cast<std::uint8_t>(CrashStage::Unknown)};
    char scene[128]{};
    char phase[96]{};
    char resource[256]{};
};

CrashTracer::CrashTracer()
    : _signalContext(std::make_unique<SignalContext>()), _store(std::make_unique<CrashEvidenceStore>())
{
}

CrashTracer::~CrashTracer()
{
    stop();
}

CrashTracer& CrashTracer::instance()
{
    static CrashTracer tracer;
    return tracer;
}

bool CrashTracer::start(const CrashEvidenceConfig& config, bool installSignalHandlersFlag)
{
    std::lock_guard lock(_mutex);
    if (_store->isOpen())
        _store->close();

    _scene = "unknown";
    _phase = "boot";
    _resource.clear();
    _detail.clear();
    _stage = CrashStage::Boot;

    if (!_store->open(config))
    {
        _error = _store->lastError();
        return false;
    }
    updateSignalContextLocked();
    _store->append(CrashRecordType::Checkpoint, CrashStage::Boot,
                  CrashEvidenceFields{_scene, _phase, _resource, _detail});

    if (installSignalHandlersFlag)
        return installSignalHandlers();
    return true;
}

void CrashTracer::stop()
{
    std::lock_guard lock(_mutex);
    if (_signalHandlersInstalled)
        uninstallSignalHandlers();
    _store->close();
}

bool CrashTracer::isActive() const
{
    std::lock_guard lock(_mutex);
    return _store->isOpen();
}

std::string CrashTracer::lastError() const
{
    std::lock_guard lock(_mutex);
    return _error;
}

void CrashTracer::updateSignalContextLocked()
{
    SignalContext& context = *_signalContext;
    const std::uint64_t revision = context.revision.load(std::memory_order_relaxed);
    context.revision.store(revision + 1, std::memory_order_release);
    copyFixedString(context.scene, sizeof(context.scene), _scene);
    copyFixedString(context.phase, sizeof(context.phase), _phase);
    copyFixedString(context.resource, sizeof(context.resource), _resource);
    context.stage.store(static_cast<std::uint8_t>(_stage), std::memory_order_release);
    context.revision.store(revision + 2, std::memory_order_release);
}

void CrashTracer::setScene(std::string_view scene, std::string_view phase, CrashStage stage)
{
    std::lock_guard lock(_mutex);
    if (!_store->isOpen())
        return;
    _scene = scene.empty() ? "unnamed-scene" : std::string(scene);
    _phase = std::string(phase);
    _stage = stage;
    updateSignalContextLocked();
    _store->append(CrashRecordType::Scene, stage,
                   CrashEvidenceFields{_scene, _phase, _resource, _detail});
}

void CrashTracer::setStage(CrashStage stage, std::string_view resource, std::string_view detail)
{
    std::lock_guard lock(_mutex);
    if (!_store->isOpen())
        return;
    _stage = stage;
    if (!resource.empty())
        _resource = std::string(resource);
    if (!detail.empty())
        _detail = std::string(detail);
    updateSignalContextLocked();
    const CrashRecordType type =
        (stage >= CrashStage::ResourceLookup && stage <= CrashStage::ResourceReady)
            ? CrashRecordType::Resource
            : CrashRecordType::Checkpoint;
    _store->append(type, stage, CrashEvidenceFields{_scene, _phase, _resource, _detail});
}

void CrashTracer::note(std::string_view detail)
{
    std::lock_guard lock(_mutex);
    if (!_store->isOpen())
        return;
    _detail = std::string(detail);
    updateSignalContextLocked();
    _store->append(CrashRecordType::Note, _stage,
                   CrashEvidenceFields{_scene, _phase, _resource, _detail});
}

void CrashTracer::markCrash(std::string_view reason)
{
    std::lock_guard lock(_mutex);
    if (!_store->isOpen())
        return;
    _stage = CrashStage::Fault;
    _detail = reason.empty() ? "uncaught crash" : std::string(reason);
    updateSignalContextLocked();
    _store->append(CrashRecordType::Crash, CrashStage::Fault,
                   CrashEvidenceFields{_scene, _phase, _resource, _detail});
}

CrashEvidenceReport CrashTracer::verify() const
{
    std::lock_guard lock(_mutex);
    return _store->verify();
}

void CrashTracer::signalTrampoline(int signalNumber)
{
    CrashTracer::instance().handleCrashSignal(signalNumber);
    std::signal(signalNumber, SIG_DFL);
    std::raise(signalNumber);
}

void CrashTracer::handleCrashSignal(int signalNumber)
{
    if (!_signalContext || !_store)
        return;

    char reason[96]{};
    std::size_t written = 0;
    static constexpr std::string_view kPrefix = "signal="sv;
    const std::size_t prefixLength = std::min(kPrefix.size(), sizeof(reason) - 1);
    std::memcpy(reason, kPrefix.data(), prefixLength);
    written += prefixLength;
    written += appendDecimal(reason + written, sizeof(reason) - written, signalNumber);

    const SignalContext& context = *_signalContext;
    const CrashEvidenceFields state{context.scene, context.phase, context.resource, reason};
    _store->writeCrashMarker(signalNumber, reason, state);
}

bool CrashTracer::installSignalHandlers()
{
    std::lock_guard lock(_mutex);
    if (_signalHandlersInstalled)
        return true;

    const int signals[] = {
        SIGSEGV, SIGABRT, SIGFPE, SIGILL,
#if defined(SIGBUS)
        SIGBUS,
#endif
    };
    for (int signalNumber : signals)
    {
        if (std::signal(signalNumber, &CrashTracer::signalTrampoline) == SIG_ERR)
        {
            _error = "Failed to install crash signal handler";
            return false;
        }
    }
    _signalHandlersInstalled = true;
    return true;
}

void CrashTracer::uninstallSignalHandlers()
{
    std::lock_guard lock(_mutex);
    if (!_signalHandlersInstalled)
        return;

    const int signals[] = {
        SIGSEGV, SIGABRT, SIGFPE, SIGILL,
#if defined(SIGBUS)
        SIGBUS,
#endif
    };
    for (int signalNumber : signals)
        std::signal(signalNumber, SIG_DFL);
    _signalHandlersInstalled = false;
}

CrashResourceScope::CrashResourceScope(std::string_view resource,
                                       CrashStage stage,
                                       std::string_view detail)
    : _resource(resource), _stage(stage)
{
    CrashTracer::instance().setStage(stage, _resource, detail.empty() ? "resource-scope-start" : detail);
}

CrashResourceScope::~CrashResourceScope()
{
    if (!_completed)
        complete(false, "resource-scope-destroyed-without-complete");
}

void CrashResourceScope::complete(bool success, std::string_view detail)
{
    if (_completed)
        return;
    _completed = true;
    CrashTracer::instance().setStage(
        success ? CrashStage::ResourceReady : CrashStage::ResourceDecode, _resource,
        detail.empty() ? (success ? "resource-scope-complete" : "resource-scope-failed") : detail);
}

}  // namespace ax
