#include "setup/menu.h"

#include <cstdint>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using n3::setup::PrepareLanguage;
using n3::setup::PrepareMenu;

int failures = 0;

void Check(bool passed, std::string_view message) {
  if (!passed) {
    std::cerr << "FAILED: " << message << '\n';
    ++failures;
  }
}

void ExpectError(auto action, std::string_view message) {
  try {
    action();
    Check(false, message);
  } catch (const std::runtime_error&) {
  }
}

void TestLanguages() {
  const std::string original = "1 \"\xff 1957\"\r\n19450 \"Other\"";
  const auto english = PrepareLanguage(original, "ENG");
  Check(english == original +
                       "\r\n1945 \"Resolution (restart)\"\r\n1946 \"1080p\"\r\n"
                       "1947 \"Anti-aliasing (restart)\"\r\n1948 \"Off\"\r\n"
                       "1949 \"Display mode\"\r\n1950 \"Fullscreen\"\r\n"
                       "1951 \"Language (restart)\"\r\n1952 \"English\"\r\n"
                       "1953 \"Video\"\r\n1954 \"VSync\"\r\n1955 \"On\"\r\n"
                       "1956 \"Anisotropic filtering\"\r\n1957 \"4x\"\r\n1958 \"Draw distance\"\r\n1959 \"1x\"\r\n",
        "preserve original bytes and append thirteen settings");
  Check(PrepareLanguage("", "FRA").contains("1949 \"Mode d\x92" "affichage\"\r\n"
                                            "1950 \"Plein \xe9" "cran\"\r\n"),
        "French punctuation and accents use Windows-1252");
  Check(PrepareLanguage("1 \"Text\"\n", "GER").starts_with(
            "1 \"Text\"\n1945 \"Aufl\xf6sung (Neustart)\"\r\n"),
        "avoid an extra blank line before German text");
  Check(PrepareLanguage("", "ITA").contains("1949 \"Modalit\xe0 schermo\"\r\n"),
        "Italian accented display label");
  Check(PrepareLanguage("", "SPA").contains("1952 \"Espa\xf1ol\"\r\n1953 \"V\xed" "deo\"\r\n"),
        "Spanish accented language and video labels");

  for (int id = 1945; id <= 1959; ++id) {
    const auto conflict = original + "\n \t" + std::to_string(id) + "\t\"Used\"";
    ExpectError([&] { PrepareLanguage(conflict, "ENG"); }, "duplicate text ID");
  }
  ExpectError([&] { PrepareLanguage(english, "ENG"); }, "already prepared language table");
  ExpectError([] { PrepareLanguage("1954 \r\n\"Used\"", "FRA"); }, "multiline ID collision");
  ExpectError([] { PrepareLanguage("", "eng"); }, "lowercase language");
  ExpectError([] { PrepareLanguage("", "JPN"); }, "unsupported language");
}

// A small, independent UITB writer. Deliberately vary line numbers, source
// indices, original positions, widths and the order of the three layers.
using Word = std::uint32_t;
using View = std::string_view;

std::string Big(Word value) {
  return {static_cast<char>(value >> 24), static_cast<char>(value >> 16),
          static_cast<char>(value >> 8), static_cast<char>(value)};
}

std::string Text(View value) {
  return Big(static_cast<Word>(value.size() + 1)) + std::string(value) + '\0';
}

struct MenuWriter {
  std::string body;
  Word count = 0;
  Word line = 1;

  void Token(View text, Word type = 3) {
    body += Big(type) + Text(text) + Big(line) + Big(line % 2);
    ++count;
  }

  void Number(Word value) {
    body += Big(5) + Big(value) + Big(line) + Big(line % 2);
    ++count;
  }

  void Property(View key, Word value) {
    Token(key);
    Token("=", 2);
    Number(value);
  }

  void Start(View kind, View name) {
    Token(kind);
    Token("(", 2);
    Token(name, 4);
    Token(")", 2);
    Token("{", 2);
  }

  void StartLayer(View name) {
    Start("LAYER", name);
    Token("ATTACH");
    Token("{", 2);
  }

  void Item(Word id, Word x, Word y) {
    Token("ADDITEM");
    Token("=", 2);
    Token("CLASSID");
    Token("(", 2);
    Number(id);
    Token(")", 2);
    Token(",", 2);
    Token("POS");
    Token("(", 2);
    Number(x);
    Token(",", 2);
    Number(y);
    Token(")", 2);
  }

  void Control(View kind, View name, Word id, Word width, Word flags, Word label = 0) {
    Start(kind, name);
    Property("CLASSID", id);
    Property("SIZE", width);
    Token(",", 2);
    Number(31);
    Property("ATTRIBUTE", flags);
    if (label) Property("TEXTID", label);
    Token("}", 2);
  }

  std::string Finish() const {
    return Big(count) + body + Big(2) + Text("first") + Text("second\xff") + Big(0);
  }
};

MenuWriter Sample() {
  MenuWriter menu;
  menu.StartLayer("SN_Option");
  constexpr Word frame[] = {0x00605003, 0x00605001, 0x00605002, 0x00603001, 0x00603002, 0x00605005};
  for (Word id : frame) menu.Item(id, 7, 8);
  menu.Token("}", 2);
  menu.Control("TEXT", "TT_OptionHelp", 0x00603002, 501, 19, 77);
  for (Word id : frame)
    if (id != 0x00603002) menu.Property("CLASSID", id);
  menu.Token("}", 2);

  menu.line = 2;
  menu.StartLayer("SN_Option2");
  for (Word id = 1; id <= 8; ++id) menu.Item(0x03905000 + id, 23, 29);
  menu.line = 3;
  for (Word id = 1; id <= 7; ++id) {
    menu.Item(0x03901000 + id, 33, 37);
    menu.Item(0x03906000 + id, 43, 47);
  }
  menu.Token("}", 2);
  menu.Control("IMAGE", "IM_OptionBGM", 0x03905001, 750, 19);
  menu.Control("BUTTON", "BT_OptionBGM", 0x03901001, 212, 3, 17);
  for (Word id = 2; id <= 8; ++id) menu.Property("CLASSID", 0x03905000 + id);
  for (Word id = 2; id <= 7; ++id) menu.Property("CLASSID", 0x03901000 + id);
  for (Word id = 1; id <= 7; ++id) menu.Property("CLASSID", 0x03906000 + id);
  menu.Token("}", 2);

  menu.line = 4;
  menu.StartLayer("SN_Option1");
  constexpr Word bands[] = {0x03805001, 0x03805002, 0x03804001, 0x03805003, 0x03805004, 0x03804002,
                            0x03805005, 0x03805006, 0x03804003, 0x03805009, 0x0380500a, 0x03804005};
  for (Word id : bands) menu.Item(id, 53, 59);
  menu.Token("}", 2);
  menu.Control("IMAGE", "IM_OptionVol_center", 0x03805001, 100, 19);
  menu.Control("IMAGE", "IM_OptionVol_right", 0x03805002, 101, 19);
  menu.Control("TEXT", "TT_OptionVol", 0x03804001, 213, 19, 18);
  for (Word id : std::span(bands).subspan<3>()) menu.Property("CLASSID", id);
  menu.Token("}", 2);
  return menu;
}

void TestLayout() {
  const auto input = Sample();
  const auto result = PrepareMenu(input.Finish());
  Check(result.starts_with(Big(input.count + 26 * 13 + 10 * 17 + 16 * 20)),
        "update the token count for all attachments and controls");
  Check(result.ends_with(Big(2) + Text("first") + Text("second\xff") + Big(0)),
        "retain the source table and footer");

  MenuWriter help;
  help.Control("TEXT", "TT_OptionHelp", 0x00603002, 501, 19, 514);
  Check(result.contains(help.body), "use the help text for the new layout");

  MenuWriter position;
  position.line = 2;
  position.Item(0x03905006, 23, 330);
  position.Item(0x03905007, 23, 432);
  position.Item(0x03905008, 23, 388);
  Check(result.contains(position.body), "move vibration, contrast preview and contrast");

  MenuWriter focus;
  auto row = [&](Word background, Word button, Word value, Word y, Word x = 925) {
    focus.line = 2;
    focus.Item(background, 430, y);
    focus.line = 3;
    focus.Item(button, 458, y + 4);
    if (value) focus.Item(value, x, y + 4);
  };
  row(0x0390500c, 0x0390100b, 0x0390400b, 516);
  row(0x0390500d, 0x0390100c, 0, 554);
  row(0x03905009, 0x03901008, 0x03904008, 122);
  row(0x0390500a, 0x03901009, 0x03904009, 166);
  row(0x0390500b, 0x0390100a, 0x0390400a, 210, 830);
  row(0x0390500e, 0x0390100d, 0x0390400c, 254);
  row(0x0390500f, 0x0390100e, 0x0390400d, 298);
  row(0x03905010, 0x0390100f, 0x0390400e, 342);
  focus.Token("}", 2);
  Check(result.contains(focus.body), "focus order, positions and source lines of added rows");

  MenuWriter controls;
  controls.line = 3;
  controls.Token("}", 2);
  controls.Control("IMAGE", "IM_OptionLanguage", 0x0390500c, 750, 19);
  controls.Control("BUTTON", "BT_OptionLanguage", 0x0390100b, 445, 3, 1951);
  controls.line = 4;
  controls.Control("TEXT", "TT_OptionLanguageValue", 0x0390400b, 213, 19, 1952);
  controls.line = 3;
  controls.Control("IMAGE", "IM_OptionVideo", 0x0390500d, 750, 19);
  controls.Control("BUTTON", "BT_OptionVideo", 0x0390100c, 445, 3, 1953);
  controls.Control("IMAGE", "IM_OptionVSync", 0x0390500e, 750, 18);
  Check(result.contains(controls.body), "visible language and video buttons precede hidden rows");

  MenuWriter mode;
  mode.line = 3;
  mode.Control("BUTTON", "BT_OptionDisplayMode", 0x0390100a, 350, 18, 1949);
  mode.line = 4;
  mode.Control("TEXT", "TT_OptionDisplayModeValue", 0x0390400a, 325, 18, 1950);
  Check(result.contains(mode.body), "wider display mode value with both controls hidden");

  MenuWriter band;
  band.line = 4;
  band.Control("IMAGE", "IM_OptionVideo_center", 0x0380500b, 100, 18);
  band.Control("IMAGE", "IM_OptionVideo_right", 0x0380500c, 101, 18);
  band.Control("TEXT", "TT_OptionVideo", 0x03804006, 213, 18, 1953);
  Check(result.contains(band.body), "hidden video heading uses original band templates");
  ExpectError([&] { PrepareMenu(result); }, "already prepared menu");
}

void TestUnrelatedText() {
  auto input = Sample();
  input.Start("TEXT", "Other");
  input.Token("ADDITEM", 4);
  input.Token("}", 2);
  const auto result = PrepareMenu(input.Finish());
  Check(result.contains(Big(4) + Text("ADDITEM")),
        "a quoted keyword in another control is ordinary text");
}

void TestInvalidMenu() {
  const auto original = Sample().Finish();
  auto invalid = [](View data, View message) {
    ExpectError([&] { PrepareMenu(data); }, message);
  };
  invalid("", "empty menu");
  invalid(original.substr(0, original.size() - 1), "truncated menu");
  invalid(original + "x", "trailing data");
  invalid(Big(1000001) + original.substr(4), "invalid token count");
  invalid(std::string(original).replace(4, 4, Big(7)), "unknown token type");
  invalid(std::string(original).replace(8, 4, Big(0xffffffff)), "oversized string");
  invalid(std::string(original).replace(12, 1, 1, '\0'), "embedded NUL");
  invalid(std::string(original).replace(17, 1, 1, 'x'), "missing NUL");
  invalid(std::string(original).replace(22, 4, Big(2)), "invalid source index");
  invalid(std::string(original).replace(original.size() - 4, 4, Big(1)), "invalid footer");
  invalid(std::string(original).replace(original.find(Big(2) + Text("first")), 4, Big(4097)),
          "excessive source count");
  invalid(std::string(original).replace(original.find("BT_OptionBGM"), 2, "XX"),
          "missing button template");
  invalid(std::string(original).replace(original.find(Big(0x03906006)), 4, Big(0x03906007)),
          "missing attachment and duplicate slider");

  auto menu = Sample();
  menu.Property("TEXTID", 1953);
  invalid(menu.Finish(), "reserved text ID");
  menu = Sample();
  menu.Number(0x0390400c);
  invalid(menu.Finish(), "reserved class ID");
  menu = Sample();
  menu.Property("CLASSID", 0x03901001);
  invalid(menu.Finish(), "duplicate class ID");
  menu = Sample();
  menu.Item(0x03901001, 1, 2);
  invalid(menu.Finish(), "extra attachment outside a layer");
  menu = Sample();
  menu.Control("TEXT", "TT_OptionVol", 123, 456, 19, 25);
  invalid(menu.Finish(), "ambiguous value template");
}

}  // namespace

int main() {
  try {
    TestLanguages();
    TestLayout();
    TestInvalidMenu();
    TestUnrelatedText();
  } catch (const std::exception& error) {
    std::cerr << "Unexpected exception: " << error.what() << '\n';
    return 1;
  }
  return failures == 0 ? 0 : 1;
}
