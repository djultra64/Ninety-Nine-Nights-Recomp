#include "setup/menu.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <vector>

namespace n3::setup {
namespace {

using View = std::string_view;
using Word = std::uint32_t;
using std::size_t;

constexpr unsigned kFirstTextId = 1945;
constexpr unsigned kDisplayModeLabel = 1949;
constexpr unsigned kLastTextId = 1959;
constexpr size_t kMaxBytes = 128 * 1024 * 1024;
constexpr Word kMaxTokens = 1'000'000;
constexpr Word kMaxSources = 4096;

// UITB uses big-endian words, length-prefixed C strings and a source
// location on every token. Text views borrow the input or string literals.
struct Token {
  Word kind = 0;
  Word number = 0;
  Word line = 0;
  Word source = 0;
  View text;
};

using Tokens = std::vector<Token>;

struct Reader {
  View data;

  View Take(size_t length) {
    if (length > data.size()) throw std::runtime_error("Truncated options menu");
    const auto result = data.substr(0, length);
    data.remove_prefix(length);
    return result;
  }

  Word ReadWord() {
    Word result = 0;
    for (char byte : Take(4)) result = (result << 8) | static_cast<unsigned char>(byte);
    return result;
  }

  View ReadText() {
    auto text = Take(ReadWord());
    if (text.empty() || text.find('\0') != text.size() - 1) {
      throw std::runtime_error("Invalid string in options menu");
    }
    text.remove_suffix(1);
    return text;
  }
};

void WriteWord(std::string& out, Word value) {
  for (int shift : {24, 16, 8, 0}) out += static_cast<char>(value >> shift);
}

void WriteToken(std::string& out, const Token& token) {
  const auto size = token.kind == 5 ? 16 : 17 + token.text.size();
  if (size > kMaxBytes - out.size()) throw std::runtime_error("Options menu too large");
  WriteWord(out, token.kind);
  if (token.kind == 5) {
    WriteWord(out, token.number);
  } else {
    WriteWord(out, static_cast<Word>(token.text.size() + 1));
    out += token.text;
    out += '\0';
  }
  WriteWord(out, token.line);
  WriteWord(out, token.source);
}

size_t ClosingBrace(const Tokens& tokens, size_t opening) {
  size_t depth = 1;
  for (size_t i = opening + 1; i < tokens.size(); ++i) {
    if (tokens[i].kind != 2) continue;
    if (tokens[i].text == "{") ++depth;
    if (tokens[i].text == "}" && --depth == 0) return i;
  }
  throw std::runtime_error("Unclosed options menu block");
}

std::span<Token> Node(Tokens& tokens, View kind, View name) {
  std::span<Token> found;
  for (size_t i = 0; i + 4 < tokens.size(); ++i) {
    if (tokens[i].text != kind || tokens[i + 1].text != "(" || tokens[i + 2].text != name ||
        tokens[i + 3].text != ")" || tokens[i + 4].kind != 2 || tokens[i + 4].text != "{") {
      continue;
    }
    if (!found.empty()) throw std::runtime_error("Duplicate options menu control");
    found = std::span(tokens).subspan(i, ClosingBrace(tokens, i + 4) + 1 - i);
  }
  if (found.empty()) throw std::runtime_error("Missing options menu control");
  return found;
}

void SetProperty(std::span<Token> node, View key, Word value) {
  Token* property = nullptr;
  for (size_t i = 0; i + 2 < node.size(); ++i) {
    if (node[i].text == key && node[i + 1].text == "=" && node[i + 2].kind == 5) {
      if (property) throw std::runtime_error("Duplicate options menu property");
      property = &node[i + 2];
    }
  }
  if (!property) throw std::runtime_error("Missing options menu property");
  property->number = value;
}

// An attachment is ADDITEM = CLASSID ( id ) , POS ( x , y ).
constexpr View kItem[] = {"ADDITEM", "=", "CLASSID", "(", "", ")", ",", "POS",
                          "(", "", ",", "", ")"};

struct Layer {
  size_t items;
  size_t controls;
};

struct Menu {
  Tokens tokens;
  View sourceTable;
  std::set<Word> classes;
  std::map<Word, size_t> attachments;
  // Insert at original token boundaries so indices remain valid throughout.
  std::map<size_t, Tokens> additions;
  Word count;

  explicit Menu(View input, bool upgrade = false) {
    if (input.size() > kMaxBytes) throw std::runtime_error("Options menu too large");
    Reader reader{input};
    count = reader.ReadWord();
    if (count > kMaxTokens || count > reader.data.size() / 16) {
      throw std::runtime_error("Invalid options menu token count");
    }
    tokens.reserve(count);
    for (Word i = 0; i < count; ++i) {
      Token token;
      token.kind = reader.ReadWord();
      if (token.kind == 5) {
        token.number = reader.ReadWord();
      } else if (token.kind >= 2 && token.kind <= 4) {
        token.text = reader.ReadText();
      } else {
        throw std::runtime_error("Unsupported options menu token type");
      }
      token.line = reader.ReadWord();
      token.source = reader.ReadWord();
      tokens.push_back(token);
    }
    sourceTable = reader.data;
    const auto sources = reader.ReadWord();
    if (sources > kMaxSources) throw std::runtime_error("Invalid options menu source count");
    for (Word i = 0; i < sources; ++i) reader.ReadText();
    if (reader.ReadWord() != 0 || !reader.data.empty()) {
      throw std::runtime_error("Invalid options menu footer");
    }
    for (size_t i = 0; i < tokens.size(); ++i) {
      if (tokens[i].source >= sources) throw std::runtime_error("Invalid menu source index");
      if (tokens[i].kind == 5) CheckId(i, upgrade);
      if (tokens[i].text == "ADDITEM") IndexItem(i);
    }
  }

  void CheckId(size_t i, bool upgrade) {
    const Word id = tokens[i].number;
    // Also reject stray references which would resolve to a new control.
    if (id == 0x03905010 || id == 0x0390100f || id == 0x0390400e ||
        (!upgrade && ((id >= 0x03905009 && id <= 0x0390500f) || (id >= 0x03901008 && id <= 0x0390100e) ||
        (id >= 0x03904008 && id <= 0x0390400d) || id == 0x0380500b ||
        id == 0x0380500c || id == 0x03804006))) {
      throw std::runtime_error("Option class ID already in use");
    }
    if (i < 2 || tokens[i - 1].text != "=") return;
    if (tokens[i - 2].text == "CLASSID" && !classes.insert(id).second) {
      throw std::runtime_error("Duplicate option class ID");
    }
    if (tokens[i - 2].text == "TEXTID" && id >= (upgrade ? 1958u : kFirstTextId) && id <= kLastTextId) {
      throw std::runtime_error("Option text ID already in use");
    }
  }

  void IndexItem(size_t i) {
    // The word ADDITEM can appear in ordinary text. Only index complete
    // instructions. FindLayer checks the entire body of each required block.
    if (i + std::size(kItem) > tokens.size()) return;
    for (size_t j = 0; j < std::size(kItem); ++j) {
      if (!kItem[j].empty() && tokens[i + j].text != kItem[j]) return;
    }
    if (tokens[i + 4].kind != 5 || tokens[i + 9].kind != 5 || tokens[i + 11].kind != 5) {
      throw std::runtime_error("Invalid menu attachment");
    }
    const auto [item, unique] = attachments.emplace(tokens[i + 4].number, i);
    if (!unique) item->second = tokens.size();  // Ambiguous in any required layer.
  }

  Layer FindLayer(View name, std::initializer_list<Word> expected) {
    const auto layer = Node(tokens, "LAYER", name);
    const auto offset = static_cast<size_t>(layer.data() - tokens.data());
    size_t start = 0;
    for (size_t i = 0; i + 1 < layer.size(); ++i) {
      if (layer[i].text == "ATTACH" && layer[i + 1].kind == 2 && layer[i + 1].text == "{") {
        if (start) throw std::runtime_error("Duplicate menu attachment block");
        start = offset + i + 2;
      }
    }
    if (!start) throw std::runtime_error("Missing menu attachment block");
    const size_t end = ClosingBrace(tokens, start - 1);
    if (end - start != std::size(kItem) * expected.size()) {
      throw std::runtime_error("Unexpected menu attachment count");
    }
    for (Word id : expected) {
      const auto item = attachments.find(id);
      if (!classes.contains(id) || item == attachments.end() || item->second < start ||
          item->second >= end || (item->second - start) % std::size(kItem) != 0) {
        throw std::runtime_error("Missing or ambiguous menu class or attachment");
      }
    }
    return {end, offset + layer.size()};
  }

  std::span<Token> Clone(size_t at, std::span<const Token> original) {
    if (original.size() > kMaxTokens - count) throw std::runtime_error("Too many menu tokens");
    count += static_cast<Word>(original.size());
    auto& output = additions[at];
    output.insert(output.end(), original.begin(), original.end());
    return std::span(output).last(original.size());
  }

  void AddItem(Layer layer, Word source, Word id, Word x, Word y) {
    const auto original = std::span(tokens).subspan(attachments.at(source), std::size(kItem));
    auto item = Clone(layer.items, original);
    item[4].number = id;
    item[9].number = x;
    item[11].number = y;
  }

  void AddControl(Layer layer, View kind, View from, View name, Word id, Word label,
                  bool hidden, Word width = 0) {
    auto node = Clone(layer.controls, Node(tokens, kind, from));
    node[2].text = name;
    SetProperty(node, "CLASSID", id);
    if (label) SetProperty(node, "TEXTID", label);
    if (hidden) SetProperty(node, "ATTRIBUTE", 18);
    if (width) SetProperty(node, "SIZE", width);
  }

  std::string Encode() const {
    std::string out;
    WriteWord(out, count);
    size_t i = 0;
    for (const auto& [position, inserted] : additions) {
      while (i < position) WriteToken(out, tokens[i++]);
      for (const auto& token : inserted) WriteToken(out, token);
    }
    while (i < tokens.size()) WriteToken(out, tokens[i++]);
    if (sourceTable.size() > kMaxBytes - out.size()) {
      throw std::runtime_error("Options menu too large");
    }
    out += sourceTable;
    return out;
  }
};

struct Row {
  View imageName, buttonName, valueName;
  Word image, button, value;
  Word label, y;
  bool hidden;
};

// Attachments determine navigation. Each page starts with the first visible
// control in this list. The video page remains hidden until the host opens it.
constexpr Row kRows[] = {
    {"IM_OptionLanguage", "BT_OptionLanguage", "TT_OptionLanguageValue",
     0x0390500c, 0x0390100b, 0x0390400b, 1951, 516, false},
    {"IM_OptionVideo", "BT_OptionVideo", "",
     0x0390500d, 0x0390100c, 0, 1953, 554, false},
    {"IM_OptionResolution", "BT_OptionResolution", "TT_OptionResolutionValue",
     0x03905009, 0x03901008, 0x03904008, 1945, 122, true},
    {"IM_OptionAntiAliasing", "BT_OptionAntiAliasing", "TT_OptionAntiAliasingValue",
     0x0390500a, 0x03901009, 0x03904009, 1947, 166, true},
    {"IM_OptionDisplayMode", "BT_OptionDisplayMode", "TT_OptionDisplayModeValue",
     0x0390500b, 0x0390100a, 0x0390400a, kDisplayModeLabel, 210, true},
    {"IM_OptionVSync", "BT_OptionVSync", "TT_OptionVSyncValue",
     0x0390500e, 0x0390100d, 0x0390400c, 1954, 254, true},
    {"IM_OptionAnisotropic", "BT_OptionAnisotropic", "TT_OptionAnisotropicValue",
     0x0390500f, 0x0390100e, 0x0390400d, 1956, 298, true},
    {"IM_OptionDrawDistance", "BT_OptionDrawDistance", "TT_OptionDrawDistanceValue",
     0x03905010, 0x0390100f, 0x0390400e, 1958, 342, true},
};

void AddRows(Menu& menu, Layer layer, bool upgrade = false) {
  for (const auto& row : kRows) {
    if (upgrade && row.label != 1958) continue;
    menu.AddItem(layer, 0x03905001, row.image, 430, row.y);
    menu.AddItem(layer, 0x03901001, row.button, 458, row.y + 4);
    // Value attachments use the button's source metadata.
    if (row.value) {
      const Word x = row.label == kDisplayModeLabel ? 830 : 925;
      menu.AddItem(layer, 0x03901001, row.value, x, row.y + 4);
    }
  }
  // Declarations for the page controls precede the three graphics controls.
  for (auto index : {0, 1, 5, 6, 7, 2, 3, 4}) {
    const auto& row = kRows[index];
    if (upgrade && row.label != 1958) continue;
    const bool mode = row.label == kDisplayModeLabel;
    menu.AddControl(layer, "IMAGE", "IM_OptionBGM", row.imageName, row.image, 0, row.hidden);
    menu.AddControl(layer, "BUTTON", "BT_OptionBGM", row.buttonName, row.button,
                    row.label, row.hidden, mode ? 350 : 445);
    if (row.value) {
      menu.AddControl(layer, "TEXT", "TT_OptionVol", row.valueName, row.value,
                      row.label + 1, row.hidden, mode ? 325 : 0);
    }
  }
}

void AddHeading(Menu& menu, Layer layer) {
  menu.AddItem(layer, 0x03805001, 0x0380500b, 0, 110);
  menu.AddItem(layer, 0x03805002, 0x0380500c, 376, 110);
  menu.AddItem(layer, 0x03804001, 0x03804006, 150, 122);
  menu.AddControl(layer, "IMAGE", "IM_OptionVol_center", "IM_OptionVideo_center",
                  0x0380500b, 0, true);
  menu.AddControl(layer, "IMAGE", "IM_OptionVol_right", "IM_OptionVideo_right",
                  0x0380500c, 0, true);
  menu.AddControl(layer, "TEXT", "TT_OptionVol", "TT_OptionVideo", 0x03804006, 1953, true);
}

void AdjustLayout(Menu& menu) {
  menu.FindLayer("SN_Option", {0x00605003, 0x00605001, 0x00605002, 0x00603001,
                               0x00603002, 0x00605005});
  const auto headings = menu.FindLayer("SN_Option1", {
      0x03805001, 0x03805002, 0x03804001, 0x03805003, 0x03805004, 0x03804002,
      0x03805005, 0x03805006, 0x03804003, 0x03805009, 0x0380500a, 0x03804005});
  const auto options = menu.FindLayer("SN_Option2", {
      0x03905001, 0x03905002, 0x03905003, 0x03905004,
      0x03905005, 0x03905006, 0x03905007, 0x03905008,
      0x03901001, 0x03901002, 0x03901003, 0x03901004, 0x03901005, 0x03901006, 0x03901007,
      0x03906001, 0x03906002, 0x03906003, 0x03906004, 0x03906005, 0x03906006, 0x03906007});

  // Move both columns up to leave room for Language and Video below the
  // contrast preview. Preserve every original horizontal coordinate.
  constexpr struct { Word id, y; } positions[] = {
      {0x03905002, 160}, {0x03905003, 198}, {0x03905004, 252}, {0x03905005, 290},
      {0x03905006, 330}, {0x03905007, 432}, {0x03905008, 388},
      {0x03901002, 164}, {0x03901003, 202}, {0x03901004, 256}, {0x03901005, 294},
      {0x03901006, 336}, {0x03901007, 392},
      {0x03906002, 164}, {0x03906003, 202}, {0x03906004, 256}, {0x03906005, 294},
      {0x03906006, 336}, {0x03906007, 392},
      {0x03805003, 244}, {0x03805004, 244}, {0x03804002, 256},
      {0x03805005, 324}, {0x03805006, 324}, {0x03804003, 336},
      {0x03805009, 380}, {0x0380500a, 380}, {0x03804005, 392},
  };
  for (const auto& [id, y] : positions) menu.tokens[menu.attachments.at(id) + 11].number = y;
  SetProperty(Node(menu.tokens, "TEXT", "TT_OptionHelp"), "TEXTID", 514);
  AddRows(menu, options);
  AddHeading(menu, headings);
}

// These tables use Windows-1252 on every platform. Keep non-ASCII bytes
// explicit so that compiler and OS locale settings cannot change them.
using Labels = std::array<View, kLastTextId - kFirstTextId + 1>;

Labels OptionLabels(View language) {
  if (language == "ENG") {
    return {"Resolution (restart)", "1080p", "Anti-aliasing (restart)", "Off",
            "Display mode", "Fullscreen", "Language (restart)", "English",
            "Video", "VSync", "On", "Anisotropic filtering", "4x", "Draw distance", "1x"};
  }
  if (language == "FRA") {
    return {"R\xe9solution (relance)", "1080p", "Anticr\xe9nelage (relance)", "Off",
            "Mode d\x92" "affichage", "Plein \xe9" "cran", "Langue (relance)", "Fran\xe7" "ais",
            "Vid\xe9o", "VSync", "Activ\xe9", "Filtrage anisotrope", "4x", "Distance d'affichage", "1x"};
  }
  if (language == "GER") {
    return {"Aufl\xf6sung (Neustart)", "1080p", "Kantengl\xe4ttung (Neustart)", "Off",
            "Anzeigemodus", "Vollbild", "Sprache (Neustart)", "Deutsch",
            "Video", "VSync", "Ein", "Anisotrope Filterung", "4x", "Sichtweite", "1x"};
  }
  if (language == "ITA") {
    return {"Risoluzione (riavvio)", "1080p", "Antialiasing (riavvio)", "Off",
            "Modalit\xe0 schermo", "Schermo intero", "Lingua (riavvio)", "Italiano",
            "Video", "VSync", "Attivato", "Filtro anisotropico", "4x", "Distanza visiva", "1x"};
  }
  if (language == "SPA") {
    return {"Resoluci\xf3n (reinicio)", "1080p", "Antialiasing (reinicio)", "Off",
            "Modo de pantalla", "Pantalla completa", "Idioma (reinicio)", "Espa\xf1ol",
            "V\xed" "deo", "VSync", "Activado", "Filtro anis\xf3tropo", "4x", "Distancia de dibujado", "1x"};
  }
  throw std::runtime_error("Unsupported text table language");
}

void CheckTextIds(View text) {
  constexpr View whitespace = " \t\r\n\f\v";
  while (!text.empty()) {
    const auto start = text.find_first_not_of(whitespace);
    if (start == View::npos) return;
    text.remove_prefix(start);
    if (text.size() > 4 && whitespace.contains(text[4])) {
      unsigned id = 0;
      const auto end = text.data() + 4;
      if (std::from_chars(text.data(), end, id).ptr == end &&
          id >= kFirstTextId && id <= kLastTextId) {
        const auto quote = text.find_first_not_of(whitespace, 4);
        if (quote != View::npos && text[quote] == '"') {
          throw std::runtime_error("Option text ID already in use");
        }
      }
    }
    const auto newline = text.find('\n');
    if (newline == View::npos) return;
    text.remove_prefix(newline + 1);
  }
}

}  // namespace

std::string UpgradeMenu(std::string_view original) {
  Menu menu(original, true);
  const auto resolution = Node(menu.tokens, "IMAGE", "IM_OptionResolution");
  const auto last = menu.attachments.at(0x0390400d);
  if (last >= menu.tokens.size() || menu.tokens.at(last + std::size(kItem)).text != "}")
    throw std::runtime_error("Unexpected previous Video menu");
  AddRows(menu, {last + std::size(kItem),
                 static_cast<size_t>(resolution.data() - menu.tokens.data())}, true);
  return menu.Encode();
}

std::string UpgradeLanguage(std::string_view original, std::string_view language) {
  const auto labels = OptionLabels(language);
  std::string result(original);
  for (unsigned id = 1958; id <= kLastTextId; ++id) {
    result += std::to_string(id) + " \"" + std::string(labels[id - kFirstTextId]) + "\"\r\n";
  }
  return result;
}

std::string PrepareMenu(std::string_view original) {
  Menu menu(original);
  AdjustLayout(menu);
  return menu.Encode();
}

std::string PrepareLanguage(std::string_view original, std::string_view language) {
  const auto labels = OptionLabels(language);
  CheckTextIds(original);
  std::string result(original);
  if (!result.empty() && !result.ends_with('\n')) result += "\r\n";
  unsigned id = kFirstTextId;
  for (auto label : labels) {
    result += std::to_string(id++);
    result += " \"";
    result += label;
    result += "\"\r\n";
  }
  return result;
}

}  // namespace n3::setup
