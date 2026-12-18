#pragma once
#include <abc/brand_config.hpp>
#include <vector>
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue5 {

// The language a name is shown in, resolved wherever the caller already knows the UI language.
enum class ModGroupLanguage : std::uint8_t {
    EnUs,
    ZhCn
};

struct ModGroupFamily {
    std::string prefix, en_us, zh_cn;
};
class ModGroupNames {
  public:
    explicit ModGroupNames(std::vector<ModGroupFamily> families = {})
        : families_(std::move(families)) {}
    // Merges schema-v1 localized category/variant names without discarding existing entries.
    void Load(const nlohmann::json &document);
    // The name of a category. An unmapped identifier still reads as a category: the known id
    // families become "角色 051" / "Character 051", and anything else keeps its own spelling. A
    // name is shown in the language it is written in: an entry with no name for the requested
    // language is generated instead of reading the other language's name, so an English page never
    // shows a Chinese one.
    [[nodiscard]] std::string Group(std::string_view token, ModGroupLanguage language) const;
    // The name of one skin inside a category. Unmapped skins keep their own spelling: they are
    // identifiers a mod author chose ("female_fashion4"), not a name the game assigned.
    [[nodiscard]] std::string Skin(std::string_view token, ModGroupLanguage language) const;
    // Whether the table names this category already, so a name learned from the game or from a
    // mod's own metadata is added without replacing a curated entry.
    [[nodiscard]] bool HasGroup(std::string_view token) const {
        return groups_.contains(std::string(token));
    }
    // The folder a category is organised into: the identifier first, so two categories can never
    // share a folder and a language switch never moves one, then the mapped name when there is one.
    [[nodiscard]] std::string Folder(std::string_view token, ModGroupLanguage language) const;

  private:
    std::vector<ModGroupFamily> families_;
    struct Name final {
        std::string en_us, zh_cn;
    };
    std::map<std::string, Name> groups_, skins_;
};

} // namespace ue5
ABC_NAMESPACE_END
