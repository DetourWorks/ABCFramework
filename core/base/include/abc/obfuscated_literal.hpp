#pragma once

#include <abc/brand_config.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

ABC_NAMESPACE_BEGIN
namespace literal {
namespace detail {

constexpr std::uint64_t Mix(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

template <typename Char, std::size_t N, std::uint64_t Key>
class Encoded final {
public:
    constexpr Encoded(const Char (&text)[N], std::uint64_t site) noexcept {
        using Unsigned = std::make_unsigned_t<Char>;
        salt_ = Mix(site ^ N ^ Key);
        for (const Char value : text)
            salt_ = Mix(salt_ ^ static_cast<Unsigned>(value));
        for (std::size_t index = 0; index < N; ++index) {
            data_[index] = static_cast<Char>(static_cast<Unsigned>(text[index]) ^ Mask(index));
        }
    }

    [[nodiscard]] std::basic_string<Char> Decode() const {
        std::basic_string<Char> text(N - 1, Char{});
        // A volatile ciphertext read keeps /O2 and LTCG from replacing the
        // decode of short literals with a plaintext constant in the image.
        const volatile Char* encoded = data_.data();
        for (std::size_t index = 0; index + 1 < N; ++index) {
            text[index] = static_cast<Char>(static_cast<std::make_unsigned_t<Char>>(encoded[index]) ^ Mask(index));
        }
        return text;
    }

private:
    constexpr std::uint64_t Mask(std::size_t index) const noexcept {
        return Mix(Key ^ salt_ ^ (static_cast<std::uint64_t>(index) * 0x100000001b3ULL));
    }

    std::array<Char, N> data_{};
    std::uint64_t salt_{};
};

}  // namespace detail

template <std::uint64_t Key, std::uint64_t Site = 0, typename Char, std::size_t N, std::size_t F>
consteval auto Make(const Char (&text)[N], const char (&file)[F]) noexcept {
    std::uint64_t site = Site;
    for (const char value : file) site = detail::Mix(site ^ static_cast<unsigned char>(value));
    return detail::Encoded<Char, N, Key>(text, site);
}

template <typename Char, std::size_t N>
std::basic_string<Char> Plain(const Char (&text)[N]) {
    return std::basic_string<Char>(text, N - 1);
}

}  // namespace literal
ABC_NAMESPACE_END

#if ABC_ENABLE_LITERAL_OBFUSCATION
#define ABC_TEXT(text)                                                        \
    ([] {                                                                    \
        constexpr auto abc_encoded_literal =                                 \
            ::abc::literal::Make<ABC_LITERAL_KEY,                            \
                (static_cast<std::uint64_t>(__LINE__) << 32) ^ __COUNTER__>(text, __FILE__); \
        return abc_encoded_literal.Decode();                                 \
    }())
#else
#define ABC_TEXT(text) (::abc::literal::Plain(text))
#endif
