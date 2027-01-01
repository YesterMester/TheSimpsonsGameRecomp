#pragma once

#include "assets.h"

#include <algorithm>
#include <string_view>

namespace simpsons::modkit {

// Use the same word matching for the in-game browsers and assets.search.
// Preserve non-ASCII bytes. Native IDs, underscores and Windows paths can
// all be pasted into the same field or searched as separate words.
class AssetQuery {
 public:
  explicit AssetQuery(std::string_view text) {
    const auto words = Fold(text);
    for (size_t i = 0; i < words.size();) {
      const auto end = words.find(' ', i);
      if (end != i) terms_.emplace_back(words.substr(i, end - i));
      if (end == std::string::npos) break;
      i = end + 1;
    }
  }

  static std::string Fold(std::string_view text) {
    std::string folded(text);
    for (auto& ch : folded) {
      if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
      else if (ch == '/' || ch == '\\' || ch == '_' || ch == '-' || ch == '.' ||
               ch == '\t' || ch == '\n') ch = ' ';
    }
    return folded;
  }

  bool Empty() const { return terms_.empty(); }

  bool Matches(std::string_view text) const {
    if (Empty()) return true;
    const auto folded = Fold(text);
    for (const auto& word : terms_)
      if (folded.find(word) == std::string::npos) return false;
    return true;
  }

  static std::string IndexText(const AssetSnapshot& snapshot, const Asset& asset) {
    std::string text = asset.name + " " + asset.native_name + " " + asset.source + " " +
                       asset.native_class + " " + asset.category + " " + asset.id;
    for (const auto& location : asset.locations) {
      text += ' ';
      text += location.stream;
      if (!location.resource_id.empty()) {
        text += ' ';
        text += location.resource_id;
      }
    }
    for (size_t index : asset.objects) {
      if (index >= snapshot.objects.size()) continue;
      const auto& object = snapshot.objects[index];
      text += ' ';
      text += object.stream;
      text += ' ';
      text += object.guid;
    }
    return text;
  }

  static std::string_view Folder(std::string_view stream) {
    const auto slash = stream.find_first_of("/\\");
    return slash == std::string_view::npos ? std::string_view{} : stream.substr(0, slash);
  }

  static bool Usage(const Asset& asset, std::string_view use) {
    if (use.empty()) return true;
    if (use == "linked") return !asset.objects.empty();
    if (use == "unlinked") return asset.objects.empty();
    if (use == "models") return asset.native_class == "MetaModel" || asset.native_class == "EARS_MESH";
    if (use == "loose") return std::any_of(asset.locations.begin(), asset.locations.end(),
                                           [](const auto& location) { return !location.container; });
    return false;
  }

  static bool Category(const Asset& asset, std::string_view category) {
    return category.empty() || asset.category == category ||
           (category == "Objects and characters" && asset.native_class == "MetaModel");
  }

 private:
  std::vector<std::string> terms_;
};

inline int ClipGroup(std::string_view name) {
  const auto words = " " + AssetQuery::Fold(name) + " ";
  const auto has = [&](std::string_view word) { return words.find(word) != std::string::npos; };
  if (has(" damage ") || has(" death ") || has(" hurt ")) return 5;
  if (has(" attack ") || has(" punch ") || has(" kick ")) return 4;
  if (has(" jump ") || has(" airstate ") || has(" fall ") || has(" land ")) return 3;
  if (has(" idle ")) return 2;
  if (has(" walk ") || has(" run ") || has(" climb ") || has(" sprint ")) return 1;
  return 6;
}

}  // namespace simpsons::modkit
