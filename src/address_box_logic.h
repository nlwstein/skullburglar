// The "Join by address..." box (stage 3 of the co-op menus): what its text means and how its on-screen keypad moves.
// Pure logic (tests/address_box_test.cpp); the dialog that draws it is address_box.h.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <rex/system/netplay_addr.h>

namespace bots::address_box {

struct Parsed {
  bool ok = false;
  std::string normalized;  // what to save: the entries joined by ", " ("" clears the list)
  std::string error;       // plain words, when !ok
  int count = 0;
};

// The text typed into the box: one or more addresses or computer names, separated like the launcher's box (comma,
// semicolon, space). Empty is fine and means "search this network only". An entry that is neither a dotted address nor a
// computer name is an error, and so is one of this computer's own addresses (`own`, plain "1.2.3.4" strings).
inline Parsed Parse(std::string_view text, const std::vector<std::string>& own = {}) {
  using namespace rex::system::netplay_addr;
  Parsed out;
  const std::vector<std::string> items = SplitHostList(text);
  for (const std::string& item : items) {
    uint32_t ip = 0;
    const bool address = ParseIpv4(item, &ip);
    if (!address && !IsHostName(item)) {
      out.error = "\"" + item + "\" is not an address (like 192.168.1.20) or a computer name.";
      return out;
    }
    if (std::find(own.begin(), own.end(), item) != own.end()) {
      out.error = item + " is this computer's own address. Type the host's.";
      return out;
    }
    if (!out.normalized.empty()) out.normalized += ", ";
    out.normalized += item;
  }
  out.ok = true;
  out.count = int(items.size());
  return out;
}

enum class Action { kChar, kBackspace, kClear, kJoin, kCancel };

struct KeySpec {
  const char* label;
  Action action;
  char ch;
};

constexpr int kCols = 4, kRows = 4;
inline const KeySpec kKeys[kCols * kRows] = {
    {"1", Action::kChar, '1'},   {"2", Action::kChar, '2'},      {"3", Action::kChar, '3'}, {"Delete", Action::kBackspace, 0},
    {"4", Action::kChar, '4'},   {"5", Action::kChar, '5'},      {"6", Action::kChar, '6'}, {".", Action::kChar, '.'},
    {"7", Action::kChar, '7'},   {"8", Action::kChar, '8'},      {"9", Action::kChar, '9'}, {",", Action::kChar, ','},
    {"0", Action::kChar, '0'},   {"Clear", Action::kClear, 0},   {"Join", Action::kJoin, 0}, {"Cancel", Action::kCancel, 0},
};

// Moves the keypad cursor (an index into kKeys) one step, wrapping at every edge.
inline int MoveCursor(int cursor, int dx, int dy) {
  int col = cursor % kCols, row = cursor / kCols;
  col = (col + dx % kCols + kCols) % kCols;
  row = (row + dy % kRows + kRows) % kRows;
  return row * kCols + col;
}

// Presses a key on the text: returns the new text. Join and Cancel leave it alone (the caller acts on them).
inline std::string Press(std::string text, const KeySpec& key, size_t max_len = 120) {
  switch (key.action) {
    case Action::kChar:
      if (text.size() < max_len) text.push_back(key.ch);
      break;
    case Action::kBackspace:
      if (!text.empty()) text.pop_back();
      break;
    case Action::kClear:
      text.clear();
      break;
    default:
      break;
  }
  return text;
}

// Controller buttons the box reads (the game's X_INPUT_GAMEPAD_* bits).
constexpr uint16_t kPadUp = 0x0001, kPadDown = 0x0002, kPadLeft = 0x0004, kPadRight = 0x0008, kPadStart = 0x0010,
                   kPadA = 0x1000, kPadB = 0x2000, kPadX = 0x4000, kPadY = 0x8000;

}  // namespace bots::address_box
