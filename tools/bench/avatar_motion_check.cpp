// c++ -std=c++20 -Wall -Wextra -Werror tools/bench/avatar_motion_check.cpp -o /tmp/avatar-check
#include "../../simpsons/src/avatar_motion.h"

#include <cassert>
#include <iostream>
#include <limits>
#include <vector>

struct Clip {
  uint32_t key;
  std::string label;
};

int main() {
  const std::vector<Clip> family{
      {1, "idle"}, {2, "walk"}, {3, "run"}, {4, "walk_run"},
      {5, "jump_horizontal_takeoff"}, {6, "jump_double_vertical_inair"},
      {7, "airstate_fall"}, {8, "jump_horizontal_land"}, {9, "airstate_land"},
      {10, "damage_small_left"}, {11, "attack_punch_01_hit"}, {12, "walk_backward"},
      {13, "idle_gun"}, {14, "Clip (12345678)"}};
  const std::vector<Clip> npc{
      {101, "idle"}, {102, "walk"}, {103, "run"}, {104, "walk_backward"},
      {105, "jump"}, {106, "airstate_fall"}, {107, "jump_land"},
      {108, "damage_small_left"}, {109, "melee_attack_01_hit"},
      {201, "idle_frink"}, {202, "walk_frink"}, {205, "jump_frink"},
      {206, "airstate_fall_frink"}, {301, "idle_hansmolemancane"},
      {302, "walk_hansmolemancane"}, {303, "run_hansmolemancane"},
      {401, "idle_gun"}, {402, "walk_gun"}, {403, "run_gun"}};
  players::AvatarMotion motion;
  int checks = 0;
  const auto expect = [&](uint32_t key, float speed, uint32_t expected, bool loop = true) {
    const auto action = motion.Select(key, speed);
    assert(action.key == expected && action.loop == loop);
    ++checks;
  };
  motion.Bind("Agnes Skinner", family, npc);
  expect(1, 0, 101);
  expect(2, 0, 102);
  expect(3, 0, 103);
  expect(4, 0.3f, 101);
  expect(4, 1, 102);
  expect(4, 0.3f, 102);
  expect(4, 0.05f, 101);
  expect(4, 4, 103);
  expect(4, 3.3f, 103);
  expect(4, 2.9f, 102);
  expect(5, 4, 105, false);
  expect(6, 4, 105, false);
  expect(7, 4, 106);
  expect(8, 4, 107, false);
  expect(9, 4, 107, false);
  expect(10, 0, 108, false);
  expect(11, 0, 109, false);
  expect(12, 0, 104);
  expect(13, 0, 101);
  expect(14, std::numeric_limits<float>::quiet_NaN(), 101);
  motion.Bind("Professor Frink", family, npc);
  expect(1, 0, 201);
  expect(2, 1, 202);
  expect(3, 6, 103);
  expect(5, 1, 205, false);
  expect(7, 1, 206);
  motion.Bind("Hans Moleman", family, npc);
  expect(1, 0, 301);
  expect(2, 1, 302);
  expect(3, 6, 303);
  expect(5, 1, 105, false);
  motion.Bind("Brawler", family, std::vector<Clip>{{999, "idle"}});
  expect(3, 6, 999);
  expect(5, 5, 999);
  motion.Bind("Brawler", family, std::vector<Clip>{{888, "walk"}});
  expect(3, 6, 888);
  expect(0, 0, 0);
  motion.Bind("Unknown", family, std::vector<Clip>{{777, "Clip (00000309)"}});
  expect(0, 5, 0);
  std::cout << checks << " avatar motion checks passed\n";
}
