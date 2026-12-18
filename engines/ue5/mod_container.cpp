#include <abc/ue5/mod_container.hpp>

#include <Windows.h>
#include <bcrypt.h>
#include <intrin.h>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue5 {
namespace {
constexpr std::size_t kMagicBytes = 8;
constexpr std::size_t nonce_offset = kMagicBytes + 3 * sizeof(std::uint64_t);
constexpr std::size_t tag_offset = nonce_offset + 12;
constexpr std::size_t header_size = tag_offset + 16;
struct Handle {
    HANDLE value;
    ~Handle() {
        if (value && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
};
struct Mapping {
    const std::uint8_t *data;
    ~Mapping() {
        if (data)
            UnmapViewOfFile(data);
    }
};
struct Provider {
    BCRYPT_ALG_HANDLE value{};
    ~Provider() {
        if (value)
            BCryptCloseAlgorithmProvider(value, 0);
    }
};
struct Binding {
    BCRYPT_KEY_HANDLE value{};
    ~Binding() {
        if (value)
            BCryptDestroyKey(value);
    }
};
struct PayloadBuffer {
    std::vector<std::uint8_t> bytes;
    ~PayloadBuffer() {
        if (!bytes.empty())
            SecureZeroMemory(bytes.data(), bytes.size());
    }
};
void RequireStatus(NTSTATUS status) {
    if (!BCRYPT_SUCCESS(status))
        throw std::runtime_error("invalid mod container payload");
}
} // namespace

ModContainerView::ModContainerView(const std::filesystem::path &package,
                                   const ModContainerFormat &format) {
    const auto &magic = format.magic;
    const auto label =
        format.error_label.empty() ? std::string{"mod"} : format.error_label + " mod";
    if (format.extension.empty() || format.key_steps.empty() || format.key_finish.empty())
        throw std::invalid_argument("custom container format is unavailable");
    Handle file{CreateFileW(package.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    LARGE_INTEGER size{};
    // The native reader accepts an ULONG payload size.
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart <= static_cast<LONGLONG>(header_size) ||
        size.QuadPart - header_size > UINT32_MAX)
        throw std::runtime_error("invalid " + label + " size");
    Handle mapping{CreateFileMappingW(file.value, nullptr, PAGE_READONLY, 0, 0, nullptr)};
    if (!mapping.value)
        throw std::runtime_error("cannot create " + label + " mapping");
    Mapping view{
        static_cast<const std::uint8_t *>(MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, 0))};
    if (!view.data)
        throw std::runtime_error("cannot map " + label + "");
    if (!std::equal(magic.begin(), magic.end(), view.data))
        throw std::runtime_error("unknown " + label + " signature or version");

    const auto payload_size = static_cast<std::size_t>(size.QuadPart) - header_size;
    std::array<std::size_t, 3> lengths{};
    std::size_t total{};
    for (std::size_t i = 0; i < lengths.size(); ++i) {
        std::uint64_t length{};
        std::memcpy(&length, view.data + kMagicBytes + i * sizeof(length), sizeof(length));
        if (!length || length > payload_size - total)
            throw std::runtime_error("invalid " + label + " section");
        lengths[i] = static_cast<std::size_t>(length);
        total += lengths[i];
    }
    if (total != payload_size)
        throw std::runtime_error("unexpected " + label + " payload size");

    Provider provider;
    RequireStatus(BCryptOpenAlgorithmProvider(&provider.value, BCRYPT_AES_ALGORITHM, nullptr, 0));
    RequireStatus(
        BCryptSetProperty(provider.value, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(BCRYPT_CHAIN_MODE_GCM)),
                          sizeof(BCRYPT_CHAIN_MODE_GCM), 0));
    Binding binding;
    {
        struct KeyMaterial {
            std::array<std::uint64_t, 4> words{}, masks{};
            ~KeyMaterial() {
                SecureZeroMemory(this, sizeof(*this));
            }
        } state;
        std::uint64_t seed{};
        std::uint32_t tail{};
        std::memcpy(&seed, view.data + nonce_offset, sizeof(seed));
        std::memcpy(&tail, view.data + nonce_offset + sizeof(seed), sizeof(tail));
        const auto adjust = [](std::uint64_t value, std::uint64_t bias, int shift) {
            const volatile auto input = value;
            return _byteswap_uint64(_rotl64(input, shift) - bias);
        };
        for (const auto &step : format.key_steps) {
            if (step.word >= state.words.size())
                throw std::invalid_argument("invalid container key word");
            const auto mixed = step.seed_mix == ModContainerSeedMix::XorTail
                                   ? (seed ^ tail)
                                   : (_byteswap_uint64(seed) + tail);
            const auto mask = _rotl64(mixed, step.mask_shift);
            state.words[step.word] ^= adjust(step.value, step.bias, step.shift) ^ mask;
            state.masks[step.word] ^= mask;
        }
        for (const auto &step : format.key_finish) {
            if (step.word >= state.words.size())
                throw std::invalid_argument("invalid container key word");
            state.words[step.word] ^=
                adjust(step.value, step.bias, step.shift) ^ state.masks[step.word];
        }
        RequireStatus(BCryptGenerateSymmetricKey(provider.value, &binding.value, nullptr, 0,
                                                 reinterpret_cast<PUCHAR>(state.words.data()),
                                                 static_cast<ULONG>(sizeof(state.words)), 0));
    }
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth;
    BCRYPT_INIT_AUTH_MODE_INFO(auth);
    auth.pbNonce = const_cast<PUCHAR>(view.data + nonce_offset);
    auth.cbNonce = 12;
    auth.pbTag = const_cast<PUCHAR>(view.data + tag_offset);
    auth.cbTag = 16;
    auth.pbAuthData = const_cast<PUCHAR>(view.data);
    auth.cbAuthData = static_cast<ULONG>(tag_offset);
    auto payload = std::make_shared<PayloadBuffer>();
    payload->bytes.resize(payload_size);
    ULONG written{};
    RequireStatus(BCryptDecrypt(binding.value, const_cast<PUCHAR>(view.data + header_size),
                                static_cast<ULONG>(payload_size), &auth, nullptr, 0,
                                payload->bytes.data(), static_cast<ULONG>(payload_size), &written,
                                0));
    if (written != payload_size)
        throw std::runtime_error("invalid mod container payload size");
    // Publish section spans only after whole-container validation.
    storage_ = payload;
    std::size_t offset{};
    for (std::size_t i = 0; i < parts_.size(); ++i) {
        parts_[i] = {payload->bytes.data() + offset, lengths[i]};
        offset += lengths[i];
    }
}

std::span<const std::uint8_t> ModContainerView::Bytes(ModContainerPart part) const {
    return parts_.at(static_cast<std::size_t>(part));
}
} // namespace ue5
ABC_NAMESPACE_END
