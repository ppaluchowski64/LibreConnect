#ifndef PACKAGE_H
#define PACKAGE_H

#ifndef NO_DISCARD
#define NO_DISCARD [[nodiscard]]
#endif

#include <DebugLog.h>
#include <type_traits>
#include <string>
#include <AsioCommon.h>
#include <Packable.h>
#include <boost/endian/conversion.hpp>
#include <fmt/ostream.h>

enum class PackageFlag : uint8_t {
    NONE                        = 0,
    FILE_REQUEST                = 1 << 1,
    FILE_RECEIVE_INFO           = 1 << 2,
    REQUEST_AWAITABLE           = 1 << 3,
    REQUEST_AWAITABLE_RESPONSE  = 1 << 4
};

inline uint8_t operator&(uint8_t l, PackageFlag r) {
    return l & static_cast<uint8_t>(r);
}

inline uint8_t operator&(PackageFlag l, uint8_t r) {
    return static_cast<uint8_t>(l) & r;
}

inline uint8_t operator|(uint8_t l, PackageFlag r) {
    return l | static_cast<uint8_t>(r);
}

inline uint8_t operator|(PackageFlag l, uint8_t r) {
    return static_cast<uint8_t>(l) | r;
}

inline uint8_t operator|(PackageFlag l, PackageFlag r) {
    return static_cast<uint8_t>(l) | static_cast<uint8_t>(r);
}

struct PackageHeader final {
    PackageTypeInt type{};
    PackageSizeInt size{};
    uint8_t        flags{};

    void Serialize(std::vector<uint8_t>& buffer, size_t& offset) const {
        SerializeObject(type, buffer, offset);
        SerializeObject(size, buffer, offset);
        SerializeObject(flags, buffer, offset);
    }
    void Deserialize(const std::vector<uint8_t>& buffer, size_t& offset) {
        DeserializeObject(type, buffer, offset);
        DeserializeObject(size, buffer, offset);
        DeserializeObject(flags, buffer, offset);
    }

    static constexpr size_t GetSerializedSize() {
        return sizeof(type) + sizeof(size) + sizeof(flags);
    }
};

inline std::ostream& operator<<(std::ostream& os, const PackageHeader& object) {
    os << "Type: " << static_cast<size_t>(object.type) << ", Size: " << static_cast<size_t>(object.size) << ", Flags: " << static_cast<size_t>(object.flags);
    return os;
}

template <>
struct fmt::formatter<PackageHeader> : fmt::ostream_formatter {};

template <PackageTypeConcept T>
class Package final {
public:
    static constexpr size_t HEADER_SIZE = PackageHeader::GetSerializedSize();

    Package() : m_header{0, 0, 0}, m_readOffset(HEADER_SIZE) {}

    Package(const Package&) = delete;
    Package& operator=(const Package&) = delete;

    Package(Package&& other) noexcept
        : m_buffer(std::move(other.m_buffer)),
          m_header(other.m_header),
          m_readOffset(other.m_readOffset) {
        other.m_buffer.clear();
        other.m_readOffset = HEADER_SIZE;
    }

    Package& operator=(Package&& other) noexcept {
        if (this != &other) {
            m_buffer = std::move(other.m_buffer);
            m_header = other.m_header;
            m_readOffset = other.m_readOffset;

            other.m_buffer.clear();
            other.m_readOffset = HEADER_SIZE;
        }

        return *this;
    }

    ~Package() = default;

    // Allocates contiguous [header (7B)][body (header.size B)] frame without zero-filling twice.
    explicit Package(const PackageHeader& header)
        : m_buffer(HEADER_SIZE + header.size),
          m_header(header),
          m_readOffset(HEADER_SIZE) {
        SyncHeaderToFrame();
    }

    NO_DISCARD PackageHeader& GetHeader() {
        return m_header;
    }

    NO_DISCARD PackageHeader GetHeaderCopy() const {
        return m_header;
    }

    void SetFlags(const uint8_t flags) {
        m_header.flags = flags;
        SyncHeaderToFrame();
    }

    void SyncHeaderToFrame() {
        if (m_buffer.size() < HEADER_SIZE) {
            m_buffer.resize(HEADER_SIZE);
        }
        size_t offset = 0;
        m_header.Serialize(m_buffer, offset);
    }

    NO_DISCARD uint8_t* GetRawBody() {
        return m_buffer.data() + HEADER_SIZE;
    }

    NO_DISCARD const uint8_t* GetRawBody() const {
        return m_buffer.data() + HEADER_SIZE;
    }

    NO_DISCARD const uint8_t* GetRawFrame() const {
        return m_buffer.data();
    }

    NO_DISCARD size_t GetFrameSize() const {
        return m_buffer.size();
    }

    NO_DISCARD std::vector<uint8_t> TakeFrame() {
        SyncHeaderToFrame();
        return std::move(m_buffer);
    }

    template <Serializable T0>
    NO_DISCARD T0 GetValue() {
        T0 value{};

        if constexpr (Packable<T0>) {
            value.Deserialize(m_buffer, m_readOffset);
        } else {
            DeserializeObject(value, m_buffer, m_readOffset);
        }

        return value;
    }

    template <Serializable T0>
    void GetValue(T0& value) {
        if constexpr (Packable<T0>) {
            value.Deserialize(m_buffer, m_readOffset);
        } else {
            DeserializeObject(value, m_buffer, m_readOffset);
        }
    }

    template <Serializable... Args>
    static Package Create(T type, const Args&... args) {
        PackageHeader header {
            static_cast<PackageTypeInt>(type),
            0,
            0
        };

        (CalculateElementSize(args, header), ...);
        Package newPackage(header);
        size_t offset = HEADER_SIZE;
        (InsertElementToBody(args, newPackage, offset), ...);

        return newPackage;
    }

    template <Serializable... Args>
    static std::unique_ptr<Package> CreateUnique(T type, const Args&... args) {
        PackageHeader header {
            static_cast<PackageTypeInt>(type),
            0,
            0
        };

        (CalculateElementSize(args, header), ...);
        std::unique_ptr<Package> newPackage = std::make_unique<Package>(header);
        size_t offset = HEADER_SIZE;
        (InsertElementToBody(args, *newPackage, offset), ...);

        return newPackage;
    }

    template <Serializable... Args>
    static std::unique_ptr<Package> CreateUniqueWithFlags(T type, const uint8_t flags, const Args&... args) {
        PackageHeader header {
            static_cast<PackageTypeInt>(type),
            0,
            flags
        };

        (CalculateElementSize(args, header), ...);
        std::unique_ptr<Package> newPackage = std::make_unique<Package>(header);
        size_t offset = HEADER_SIZE;
        (InsertElementToBody(args, *newPackage, offset), ...);

        return newPackage;
    }

private:
    template <Serializable T0>
    static void InsertElementToBody(const T0& arg, Package& package, size_t& offset) {
        if constexpr (Packable<T0>) {
            arg.Serialize(package.m_buffer, offset);
        } else {
            SerializeObject(arg, package.m_buffer, offset);
        }
    }

    template <Serializable T0>
    static void CalculateElementSize(const T0& arg, PackageHeader& header) {
        if constexpr (Packable<T0>) {
            header.size += static_cast<PackageSizeInt>(arg.GetSerializedSize());
        } else {
            header.size += static_cast<PackageSizeInt>(GetObjectSerializedSize(arg));
        }
    }

    std::vector<uint8_t> m_buffer;
    PackageHeader        m_header{};
    size_t               m_readOffset{HEADER_SIZE};
};

#endif //PACKAGE_H
