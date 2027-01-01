#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace players {

// Translate an action, never a skeleton or a clip pointer. Keys returned by
// Select are drawn exclusively from the destination actor's verified bank.
class AvatarMotion {
 public:
  struct Action {
    uint32_t key = 0;
    bool loop = false;
  };

  template <class Clips>
  void Bind(std::string_view name, const Clips& source, const Clips& destination) {
    *this = {};
    std::unordered_map<std::string_view, uint32_t> available;
    for (const auto& clip : destination)
      available.emplace(clip.label, clip.key);
    const auto find = [&](std::string_view label) -> uint32_t {
      const auto it = available.find(label);
      return it == available.end() ? 0 : it->second;
    };
    const auto movement = [&](const std::string& label) -> uint32_t {
      if (name == "Professor Frink") {
        if (const auto key = find(label + "_frink")) return key;
      } else if (name == "Hans Moleman") {
        if (const auto key = find(label + "_hansmolemancane")) return key;
      }
      return find(label);
    };
    idle_ = movement("idle");
    walk_ = movement("walk");
    run_ = movement("run");
    if (!walk_) walk_ = run_;
    if (!run_) run_ = walk_;
    for (const auto& clip : source) {
      const std::string_view label = clip.label;
      Action action;
      if (label == "run") action = {run_, true};
      else if (label == "walk") action = {walk_, true};
      else if (label == "walk_backward") action = {find(label), true};
      else if (label == "airstate_land" || label == "jump_land" ||
               (label.starts_with("jump_") && label.ends_with("_land")))
        action = {find("jump_land")};
      else if (label == "airstate_fall") action = {movement("airstate_fall"), true};
      else if (label == "jump" || label == "jump_forward" || label == "jump_double" ||
               label == "jump_double_forward" || (label.starts_with("jump_") &&
               (label.ends_with("_takeoff") || label.ends_with("_inair"))))
        action = {movement("jump")};
      else if (label.starts_with("damage_small_") || label.starts_with("melee_attack_") ||
               label.starts_with("attack_punch_")) {
        action = {find(label), label.ends_with("_idle")};
        if (!action.key && label.starts_with("attack_punch_"))
          action.key = find("melee_attack_" + std::string(label.substr(13)));
      }
      if (action.key) actions_.emplace(clip.key, action);
    }
  }

  // Blended player locomotion (walk_run), hidden actors and unknown actions
  // can have no single corresponding clip. Use horizontal motion with a
  // dead band at each boundary so small speed changes don't restart clips.
  Action Select(uint32_t source_key, float speed) {
    moving_ = std::isfinite(speed) && speed > (moving_ ? 0.12f : 0.35f);
    running_ = moving_ && speed > (running_ ? 3.0f : 3.8f);
    const auto it = actions_.find(source_key);
    if (it != actions_.end()) return it->second;
    if (moving_ && walk_) return {running_ ? run_ : walk_, true};
    return {idle_, true};
  }

 private:
  std::unordered_map<uint32_t, Action> actions_;
  uint32_t idle_ = 0, walk_ = 0, run_ = 0;
  bool moving_ = false, running_ = false;
};

}  // namespace players
