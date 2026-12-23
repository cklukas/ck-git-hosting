// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/docs_search.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <unordered_map>

#include "ckgit/hash.hpp"
#include "ckgit/text.hpp"

namespace ckgit {
namespace {

// ---- characters ------------------------------------------------------------

struct Range {
  char32_t first, last;
};

bool within(char32_t character, const Range* begin, const Range* end) {
  return std::any_of(begin, end, [character](const Range& range) { return character >= range.first && character <= range.last; });
}
template <std::size_t Count>
bool within(char32_t character, const std::array<Range, Count>& ranges) {
  return within(character, ranges.data(), ranges.data() + ranges.size());
}

// Scripts written without spaces between words: Thai, Lao, Burmese, Khmer,
// Japanese and Chinese. (Korean has spaces.)
constexpr std::array<Range, 10> kUnspaced{{{0x0e01, 0x0e3a}, {0x0e40, 0x0ede}, {0x1000, 0x109f}, {0x1780, 0x17dd}, {0x3005, 0x3007},
                                           {0x3041, 0x30fa}, {0x30fc, 0x30ff}, {0x3400, 0x9fff}, {0xf900, 0xfaff}, {0x20000, 0x323af}}};

// Marks that change how a character looks, not which word it is in: accents
// written on their own, vowel points, joiners and the soft hyphen.
constexpr std::array<Range, 13> kIgnored{{{0x00ad, 0x00ad}, {0x0300, 0x036f}, {0x0483, 0x0489}, {0x0591, 0x05bd}, {0x05bf, 0x05c7},
                                          {0x0640, 0x0640}, {0x064b, 0x065f}, {0x0670, 0x0670}, {0x200b, 0x200f}, {0x2060, 0x2064},
                                          {0x20d0, 0x20f0}, {0xfe00, 0xfe0f}, {0xfeff, 0xfeff}}};

// Punctuation and symbols.
constexpr std::array<Range, 50> kSeparators{{
    {0x0080, 0x00a9}, {0x00ab, 0x00b1}, {0x00b4, 0x00b4}, {0x00b6, 0x00b8}, {0x00bb, 0x00bf}, {0x00d7, 0x00d7}, {0x00f7, 0x00f7},
    {0x02c2, 0x02df}, {0x037e, 0x037e}, {0x0387, 0x0387}, {0x055a, 0x055f}, {0x0589, 0x058f}, {0x05be, 0x05be}, {0x05f3, 0x05f4},
    {0x0600, 0x060f}, {0x061b, 0x061f}, {0x066a, 0x066d}, {0x06d4, 0x06d4}, {0x0964, 0x0965}, {0x0970, 0x0970}, {0x0e3f, 0x0e3f},
    {0x0edf, 0x0eff}, {0x1360, 0x1368}, {0x17d4, 0x17db}, {0x2000, 0x200a}, {0x2010, 0x205f}, {0x207a, 0x207e}, {0x208a, 0x208e},
    {0x20a0, 0x20cf}, {0x2100, 0x2101}, {0x2116, 0x2117}, {0x2120, 0x2122}, {0x2190, 0x2bff}, {0x2e00, 0x2e7f}, {0x3000, 0x3004},
    {0x3008, 0x3020}, {0x3030, 0x3030}, {0x303d, 0x303f}, {0x30fb, 0x30fb}, {0xe000, 0xf8ff}, {0xfd3e, 0xfd3f}, {0xfe10, 0xfe19},
    {0xfe30, 0xfe6f}, {0xff01, 0xff0f}, {0xff1a, 0xff20}, {0xff3b, 0xff40}, {0xff5b, 0xff65}, {0xffe0, 0xfffd}, {0x1f000, 0x1faff},
    {0xe0000, 0x10ffff}}};

// Letters written differently for the same word, each with what the index
// holds instead. Lower case is made of the regular ranges by foldCharacter.
struct Folding {
  std::string_view to, from;
};
constexpr Folding kFoldings[] = {
    {"0", "⁰₀"}, {"1", "¹₁"}, {"2", "²₂"}, {"3", "³₃"}, {"4", "⁴₄"}, {"5", "⁵₅"}, {"6", "⁶₆"}, {"7", "⁷₇"}, {"8", "⁸₈"},
    {"9", "⁹₉"}, {"a", "ªàáâãäåĀāĂăĄąǍǎǞǟǠǡǺǻȀȁȂȃȦȧₐḀḁẠạẢảẤấẦầẨẩẪẫẬậẮắẰằẲẳẴẵẶặ"}, {"ae", "æǢǣǼǽ"}, {"aʾ", "ẚ"}, {"b", "ḂḃḄḅḆḇ"},
    {"c", "çĆćĈĉĊċČčḈḉ"}, {"d", "ðĎďĐđḊḋḌḍḎḏḐḑḒḓ"}, {"dz", "ǄǅǆǱǲǳ"}, {"e", "èéêëĒēĔĕĖėĘęĚěȄȅȆȇȨȩₑḔḕḖḗḘḙḚḛḜḝẸẹẺẻẼẽẾếỀềỂểỄễỆệ"},
    {"f", "ƑƒḞḟ"}, {"ff", "ﬀ"}, {"ffi", "ﬃ"}, {"ffl", "ﬄ"}, {"fi", "ﬁ"}, {"fl", "ﬂ"}, {"g", "ĜĝĞğĠġĢģǦǧǴǵḠḡ"},
    {"h", "ĤĥĦħȞȟₕḢḣḤḥḦḧḨḩḪḫẖ"}, {"i", "ìíîïĨĩĪīĬĭĮįİıǏǐȈȉȊȋⁱḬḭḮḯỈỉỊị"}, {"ij", "Ĳĳ"}, {"j", "Ĵĵǰⱼ"}, {"k", "ĶķĸǨǩₖḰḱḲḳḴḵ"},
    {"l", "ĹĺĻļĽľŁłₗḶḷḸḹḺḻḼḽ"}, {"lj", "Ǉǈǉ"}, {"m", "ₘḾḿṀṁṂṃ"}, {"n", "ñŃńŅņŇňŊŋǸǹⁿₙṄṅṆṇṈṉṊṋ"}, {"nj", "Ǌǋǌ"},
    {"o", "ºòóôõöøŌōŎŏŐőƠơǑǒǪǫǬǭǾǿȌȍȎȏȪȫȬȭȮȯȰȱₒṌṍṎṏṐṑṒṓỌọỎỏỐốỒồỔổỖỗỘộỚớỜờỞởỠỡỢợ"}, {"oe", "Œœ"}, {"p", "ₚṔṕṖṗ"},
    {"r", "ŔŕŖŗŘřȐȑȒȓṘṙṚṛṜṝṞṟ"}, {"s", "ŚśŜŝŞşŠšſȘșₛṠṡṢṣṤṥṦṧṨṩẛ"}, {"ss", "ßẞ"}, {"st", "ﬅﬆ"}, {"t", "ŢţŤťŦŧȚțₜṪṫṬṭṮṯṰṱẗ"},
    {"th", "þ"}, {"u", "ùúûüŨũŪūŬŭŮůŰűŲųƯưǓǔǕǖǗǘǙǚǛǜȔȕȖȗṲṳṴṵṶṷṸṹṺṻỤụỦủỨứỪừỬửỮữỰự"}, {"v", "ṼṽṾṿⱽ"}, {"w", "ŴŵẀẁẂẃẄẅẆẇẈẉẘ"},
    {"x", "ₓẊẋẌẍ"}, {"y", "ýÿŶŷŸȲȳẎẏẙỲỳỴỵỶỷỸỹ"}, {"z", "ŹźŻżŽžẐẑẒẓẔẕ"}, {"ƀ", "Ƀ"}, {"ƃ", "Ƃ"}, {"ƅ", "Ƅ"}, {"ƈ", "Ƈ"},
    {"ƌ", "Ƌ"}, {"ƕ", "Ƕ"}, {"ƙ", "Ƙ"}, {"ƚ", "Ƚ"}, {"ƞ", "Ƞ"}, {"ƣ", "Ƣ"}, {"ƥ", "Ƥ"}, {"ƨ", "Ƨ"}, {"ƭ", "Ƭ"}, {"ƴ", "Ƴ"},
    {"ƶ", "Ƶ"}, {"ƹ", "Ƹ"}, {"ƽ", "Ƽ"}, {"ƿ", "Ƿ"}, {"ǝ", "Ǝ"}, {"ǥ", "Ǥ"}, {"ȝ", "Ȝ"}, {"ȣ", "Ȣ"}, {"ȥ", "Ȥ"}, {"ȼ", "Ȼ"},
    {"ȿ", "Ȿ"}, {"ɀ", "Ɀ"}, {"ɂ", "Ɂ"}, {"ɇ", "Ɇ"}, {"ɉ", "Ɉ"}, {"ɋ", "Ɋ"}, {"ɍ", "Ɍ"}, {"ɏ", "Ɏ"}, {"ɐ", "Ɐ"}, {"ɑ", "Ɑ"},
    {"ɒ", "Ɒ"}, {"ɓ", "Ɓ"}, {"ɔ", "Ɔ"}, {"ɖ", "Ɖ"}, {"ɗ", "Ɗ"}, {"ə", "Əₔ"}, {"ɛ", "Ɛ"}, {"ɠ", "Ɠ"}, {"ɣ", "Ɣ"}, {"ɨ", "Ɨ"},
    {"ɩ", "Ɩ"}, {"ɫ", "Ɫ"}, {"ɯ", "Ɯ"}, {"ɱ", "Ɱ"}, {"ɲ", "Ɲ"}, {"ɵ", "Ɵ"}, {"ɽ", "Ɽ"}, {"ʀ", "Ʀ"}, {"ʃ", "Ʃ"}, {"ʈ", "Ʈ"},
    {"ʉ", "Ʉ"}, {"ʊ", "Ʊ"}, {"ʋ", "Ʋ"}, {"ʌ", "Ʌ"}, {"ʒ", "ƷǮǯ"}, {"ʼn", "ŉ"}, {"ͻ", "Ͻ"}, {"ͼ", "Ͼ"}, {"ͽ", "Ͽ"},
    {"α", "ΆάἀἁἂἃἄἅἆἇἈἉἊἋἌἍἎἏὰάᾰᾱᾶᾸᾹᾺΆ"}, {"αι", "ᾀᾁᾂᾃᾄᾅᾆᾇᾈᾉᾊᾋᾌᾍᾎᾏᾲᾳᾴᾷᾼ"}, {"β", "ϐ"}, {"ε", "ΈέϵἐἑἒἓἔἕἘἙἚἛἜἝὲέῈΈ"},
    {"η", "ΉήἠἡἢἣἤἥἦἧἨἩἪἫἬἭἮἯὴήῆῊΉ"}, {"ηι", "ᾐᾑᾒᾓᾔᾕᾖᾗᾘᾙᾚᾛᾜᾝᾞᾟῂῃῄῇῌ"}, {"θ", "ϑϴ"}, {"ι", "ΊΐΪίϊἰἱἲἳἴἵἶἷἸἹἺἻἼἽἾἿὶίιῐῑῒΐῖῗῘῙῚΊ"},
    {"κ", "ϰ"}, {"μ", "µ"}, {"ο", "ΌόὀὁὂὃὄὅὈὉὊὋὌὍὸόῸΌ"}, {"π", "ϖ"}, {"ρ", "ϱῤῥῬ"}, {"σ", "ςϲϹ"},
    {"υ", "ΎΫΰϋύϒϓϔὐὑὒὓὔὕὖὗὙὛὝὟὺύῠῡῢΰῦῧῨῩῪΎ"}, {"φ", "ϕ"}, {"ω", "ΏώὠὡὢὣὤὥὦὧὨὩὪὫὬὭὮὯὼώῶῺΏ"}, {"ωι", "ᾠᾡᾢᾣᾤᾥᾦᾧᾨᾩᾪᾫᾬᾭᾮᾯῲῳῴῷῼ"},
    {"ϗ", "Ϗ"}, {"ϙ", "Ϙ"}, {"ϛ", "Ϛ"}, {"ϝ", "Ϝ"}, {"ϟ", "Ϟ"}, {"ϡ", "Ϡ"}, {"ϣ", "Ϣ"}, {"ϥ", "Ϥ"}, {"ϧ", "Ϧ"}, {"ϩ", "Ϩ"},
    {"ϫ", "Ϫ"}, {"ϭ", "Ϭ"}, {"ϯ", "Ϯ"}, {"ϸ", "Ϸ"}, {"ϻ", "Ϻ"}, {"а", "ӑӓ"}, {"г", "ѓ"}, {"е", "ѐёӗ"}, {"ж", "Ӂӂӝ"}, {"з", "ӟ"},
    {"и", "ѝӣӥ"}, {"к", "ќ"}, {"о", "ӧ"}, {"у", "ўӯӱӳ"}, {"ч", "ӵ"}, {"ы", "ӹ"}, {"э", "ӭ"}, {"і", "ї"}, {"ѵ", "ѷ"}, {"ӄ", "Ӄ"},
    {"ӆ", "Ӆ"}, {"ӈ", "Ӈ"}, {"ӊ", "Ӊ"}, {"ӌ", "Ӌ"}, {"ӎ", "Ӎ"}, {"ӏ", "Ӏ"}, {"ә", "ӛ"}, {"ө", "ӫ"}, {"ᵽ", "Ᵽ"}, {"ỻ", "Ỻ"},
    {"ỽ", "Ỽ"}, {"ỿ", "Ỿ"}, {"ⱡ", "Ⱡ"}, {"ⱥ", "Ⱥ"}, {"ⱦ", "Ⱦ"}, {"ⱨ", "Ⱨ"}, {"ⱪ", "Ⱪ"}, {"ⱬ", "Ⱬ"}, {"ⱳ", "Ⱳ"}, {"ⱶ", "Ⱶ"},
    {"ا", "آأإٱ"}, {"ه", "ة"}, {"ي", "ى"},
};

// What a query may hold although no page does: the script folds an accent or
// a capital letter by itself but cannot know these.
constexpr std::u32string_view kAlwaysListed = U"\u00df\u1e9e\u00e6\u00c6\u0153\u0152\u00f8\u00d8\u0142\u0141\u0111\u0110\u00f0\u00d0\u00fe\u00de\u0131\u03c2";

char32_t decodeCharacter(std::string_view text, std::size_t& at) {
  const auto byte = [&](std::size_t index) { return static_cast<unsigned char>(index < text.size() ? text[index] : 0); };
  const unsigned lead = byte(at);
  std::size_t length = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
  char32_t value = length == 1 ? lead : lead & (0x7fu >> length);
  for (std::size_t index = 1; index < length; ++index) value = (value << 6) | (byte(at + index) & 0x3fu);
  at += length;
  return value;
}

void appendUtf8(std::string& out, char32_t value) {
  if (value < 0x80) {
    out += static_cast<char>(value);
  } else if (value < 0x800) {
    out += static_cast<char>(0xc0 | (value >> 6));
    out += static_cast<char>(0x80 | (value & 0x3f));
  } else if (value < 0x10000) {
    out += static_cast<char>(0xe0 | (value >> 12));
    out += static_cast<char>(0x80 | ((value >> 6) & 0x3f));
    out += static_cast<char>(0x80 | (value & 0x3f));
  } else {
    out += static_cast<char>(0xf0 | (value >> 18));
    out += static_cast<char>(0x80 | ((value >> 12) & 0x3f));
    out += static_cast<char>(0x80 | ((value >> 6) & 0x3f));
    out += static_cast<char>(0x80 | (value & 0x3f));
  }
}

bool isAsciiWord(char32_t value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') || value == '_';
}

char32_t lowerCase(char32_t value) {
  if ((value >= 'A' && value <= 'Z') || (value >= 0xc0 && value <= 0xde && value != 0xd7) ||
      (value >= 0x391 && value <= 0x3a9 && value != 0x3a2) || (value >= 0x410 && value <= 0x42f)) {
    return value + 32;
  }
  if (value >= 0x400 && value <= 0x40f) return value + 80;
  if ((value >= 0x460 && value <= 0x480) || (value >= 0x48a && value <= 0x4be) || (value >= 0x4d0 && value <= 0x52e)) return value | 1;
  if (value >= 0x531 && value <= 0x556) return value + 48;
  return value;
}

enum class Kind { kSeparator, kIgnored, kLetter, kUnspaced };

struct Folded {
  Kind kind = Kind::kSeparator;
  std::string text;
};

Folded foldCharacter(char32_t value) {
  static const auto table = [] {
    std::unordered_map<char32_t, std::string_view> made;
    for (const auto& folding : kFoldings) {
      for (std::size_t at = 0; at < folding.from.size();) made.emplace(decodeCharacter(folding.from, at), folding.to);
    }
    return made;
  }();
  if (value < 0x80) {
    if (!isAsciiWord(value)) return {};
    return {Kind::kLetter, std::string(1, static_cast<char>(lowerCase(value)))};
  }
  if (within(value, kUnspaced)) {
    std::string text;
    appendUtf8(text, value);
    return {Kind::kUnspaced, text};
  }
  if (within(value, kIgnored)) return {Kind::kIgnored, {}};
  if (value >= 0xff10 && value <= 0xff5a && !within(value, kSeparators)) return foldCharacter(value - 0xfee0);  // full width ASCII
  if (within(value, kSeparators)) return {};
  for (const auto candidate : {value, lowerCase(value)}) {
    if (const auto found = table.find(candidate); found != table.end()) return {Kind::kLetter, std::string(found->second)};
  }
  std::string text;
  appendUtf8(text, lowerCase(value));
  return {Kind::kLetter, text};
}

// ---- words -----------------------------------------------------------------

struct Character {
  std::string folded;
  char type;  // `U` an ASCII capital, `d` an ASCII digit, `_`, `l` any other letter
};

std::string joinCharacters(const std::vector<Character>& run, std::size_t begin, std::size_t end) {
  std::string word;
  for (std::size_t at = begin; at < std::min(end, begin + kMaximumDocsSearchWordChars); ++at) word += run[at].folded;
  return word;
}

std::vector<std::string> wordForms(const std::vector<Character>& run) {
  std::vector<std::string> forms{joinCharacters(run, 0, run.size())};
  for (std::size_t begin = 0; begin < run.size();) {
    if (run[begin].type == '_') {
      ++begin;
      continue;
    }
    // A part ends at `_`, where a digit meets a letter, before a capital
    // after a small letter, and before the last of several capitals that a
    // small letter follows: HTTP|Server.
    std::size_t end = begin + 1;
    for (; end < run.size() && run[end].type != '_'; ++end) {
      const char before = run[end - 1].type, here = run[end].type;
      if ((before == 'd') != (here == 'd') || (before == 'l' && here == 'U') ||
          (before == 'U' && here == 'U' && end + 1 < run.size() && run[end + 1].type == 'l')) {
        break;
      }
    }
    if (end - begin > 1 && (begin > 0 || end < run.size())) forms.push_back(joinCharacters(run, begin, end));
    begin = end;
  }
  return forms;
}

// Calls `word` with the forms of each word of `text`, in order, and
// `character` with each character beyond ASCII.
template <typename Word, typename Seen>
void eachWord(std::string_view text, const Word& word, const Seen& character) {
  std::vector<Character> run;
  Kind kind = Kind::kSeparator;
  const auto flush = [&](std::size_t end) {
    if (kind == Kind::kUnspaced) {
      for (std::size_t at = 0; at + 1 < run.size(); ++at) word(std::vector<std::string>{run[at].folded + run[at + 1].folded});
      word(std::vector<std::string>{run.back().folded});
    } else if (kind == Kind::kLetter) {
      auto forms = wordForms(run);
      // The names of programming languages: C++, C#, F#.
      const auto rest = text.substr(end);
      if (run.size() == 1 && run[0].folded.size() == 1 && run[0].type != 'd' && run[0].type != '_') {
        const std::string_view sign = rest.starts_with("++") ? "++" : rest.starts_with('#') ? "#" : "";
        if (!sign.empty() && (rest.size() == sign.size() || !isAsciiWord(static_cast<unsigned char>(rest[sign.size()])))) {
          forms.insert(forms.begin(), forms.front() + std::string(sign));
        }
      }
      word(forms);
    }
    run.clear();
    kind = Kind::kSeparator;
  };
  for (std::size_t at = 0; at < text.size();) {
    const std::size_t begin = at;
    const char32_t value = decodeCharacter(text, at);
    if (value >= 0x80) character(value);
    auto folded = foldCharacter(value);
    if (folded.kind == Kind::kIgnored) continue;
    if (folded.kind != kind && kind != Kind::kSeparator) flush(begin);
    if (folded.kind == Kind::kSeparator) continue;
    kind = folded.kind;
    run.push_back({std::move(folded.text), value >= 'A' && value <= 'Z' ? 'U' : value >= '0' && value <= '9' ? 'd' : value == '_' ? '_' : 'l'});
  }
  if (kind != Kind::kSeparator) flush(text.size());
}

std::u16string toUtf16(std::string_view text) {
  std::u16string out;
  for (std::size_t at = 0; at < text.size();) {
    char32_t value = decodeCharacter(text, at);
    if (value >= 0x10000) {
      value -= 0x10000;
      out += static_cast<char16_t>(0xd800 + (value >> 10));
      out += static_cast<char16_t>(0xdc00 + (value & 0x3ff));
    } else {
      out += static_cast<char16_t>(value);
    }
  }
  return out;
}

std::string toUtf8(std::u16string_view text) {
  std::string out;
  for (std::size_t at = 0; at < text.size(); ++at) {
    char32_t value = text[at];
    if (value >= 0xd800 && value < 0xdc00 && at + 1 < text.size()) value = 0x10000 + ((value - 0xd800) << 10) + (text[++at] - 0xdc00u);
    appendUtf8(out, value);
  }
  return out;
}

// ---- writing ---------------------------------------------------------------

std::string json(std::string_view value) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string out = "\"";
  for (std::size_t at = 0; at < value.size(); ++at) {
    const auto byte = static_cast<unsigned char>(value[at]);
    if (byte == '"' || byte == '\\') {
      out += '\\';
      out += static_cast<char>(byte);
    } else if (byte < 0x20) {
      out += "\\u00";
      out += kHex[byte >> 4];
      out += kHex[byte & 0x0f];
    } else if (value.substr(at, 3) == "\xe2\x80\xa8" || value.substr(at, 3) == "\xe2\x80\xa9") {
      // Line separators, which older script engines refuse inside a string.
      out += value[at + 2] == '\xa8' ? "\\u2028" : "\\u2029";
      at += 2;
    } else {
      out += static_cast<char>(byte);
    }
  }
  return out + "\"";
}

std::string number(std::size_t value, int base) {
  std::array<char, 24> digits{};
  const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value, base).ptr;
  return std::string(digits.data(), end);
}

// `word` after `previous`: how many UTF-16 units they share, as one base-36
// digit, and the rest.
std::string frontCoded(const std::u16string& previous, const std::u16string& word) {
  std::size_t shared = 0;
  while (shared < 35 && shared < previous.size() && shared < word.size() && previous[shared] == word[shared]) ++shared;
  if (shared > 0 && word[shared - 1] >= 0xd800 && word[shared - 1] < 0xdc00) --shared;  // never half a character
  return number(shared, 36) + toUtf8(std::u16string_view(word).substr(shared));
}

std::string script(std::string_view name, const std::string& data) { return "ckdocsSearch([" + json(name) + "," + data + "])\n"; }

// How much a word says about a field it occurs in `times` times, among
// `length` words, in four steps: often says more than once, less and less so,
// and a short text more than a long one. The typical lengths are fixed rather
// than the site's own average, so that a change to one page leaves the entries
// of all the others as they are.
std::uint8_t impactOf(std::size_t times, std::size_t length, std::size_t typical) {
  const std::size_t norm = 250 + 750 * std::min(length, typical * 40) / typical;
  const std::size_t value = times * 2200 * 1000 / (times * 1000 + 1200 * norm / 1000);
  return value < 700 ? 0 : value < 1150 ? 1 : value < 1600 ? 2 : 3;
}

constexpr std::size_t kTypicalLengths[4] = {150, 25, 5, 5};

}  // namespace

std::vector<std::vector<std::string>> docsSearchWords(std::string_view text) {
  std::vector<std::vector<std::string>> words;
  eachWord(text, [&](std::vector<std::string> forms) { words.push_back(std::move(forms)); }, [](char32_t) {});
  return words;
}

void DocsSearchIndex::count(std::string_view text, Field field) {
  eachWord(
      text,
      [&](const std::vector<std::string>& forms) {
        ++lengths_[static_cast<std::size_t>(field)];
        for (const auto& form : forms) {
          auto& counted = counts_[toUtf16(form)];
          if (counted.times == 0 || field > counted.field) counted = {field, 0};
          if (counted.field == field) ++counted.times;
        }
      },
      [&](char32_t character) { characters_.insert(character); });
}

void DocsSearchIndex::endSection() {
  for (const auto& [word, counted] : counts_) {
    const auto field = static_cast<std::size_t>(counted.field);
    words_[word].push_back({section_, counted.field, impactOf(counted.times, lengths_[field], kTypicalLengths[field])});
  }
  counts_.clear();
  std::fill(std::begin(lengths_), std::end(lengths_), 0);
  ++section_;
}

void DocsSearchIndex::add(const DocsSearchPage& page) {
  // The first section is the page itself. A heading that only repeats the
  // title above the page's opening text is not a second result beside it.
  auto sections = page.sections;
  if (sections.empty()) sections.emplace_back();
  if (sections.size() > 1 && sections[1].heading == page.title) {
    sections[0].text += (sections[0].text.empty() || sections[1].text.empty() ? "" : " ") + sections[1].text;
    sections.erase(sections.begin() + 1);
  }
  const auto countFields = [&] {
    count(page.title, Field::kTitle);
    for (const auto* labels : {&page.tags, &page.keywords}) {
      for (const auto& label : *labels) count(label, Field::kHeading);
    }
    count(page.description, Field::kAbout);
    count(page.author, Field::kAbout);
  };
  countFields();
  std::string entry = "[" + json(page.title) + "," + json(page.url) + "," + json(page.description) + ",[";
  for (std::size_t index = 0; index < page.tags.size(); ++index) entry += (index > 0 ? "," : "") + json(page.tags[index]);
  entry += "],[";
  for (std::size_t index = 0; index < sections.size(); ++index) {
    const auto& section = sections[index];
    count(section.heading, Field::kHeading);
    count(section.text, Field::kText);
    endSection();
    entry += std::string(index > 0 ? "," : "") + "[" + json(section.anchor) + "," + json(section.heading) + "," + json(section.text) + "]";
  }
  pages_.push_back(entry + "]]");
  sections_per_page_.push_back(sections.size());
}

std::vector<std::pair<std::string, std::string>> DocsSearchIndex::files() const {
  std::vector<std::pair<std::string, std::string>> parts;

  // The words, in order, cut into parts; and all of them without their places.
  std::vector<std::string> first_words;
  std::string words, part;
  std::u16string previous_word, previous_in_part;
  const auto endPart = [&] {
    if (part.empty()) return;
    const std::string name = "t" + std::to_string(first_words.size() - 1);
    parts.emplace_back(name, script(name, json(part)));
    part.clear();
    previous_in_part.clear();
  };
  for (const auto& [word, postings] : words_) {
    words += (words.empty() ? "" : ";") + frontCoded(previous_word, word);
    previous_word = word;
    if (part.empty()) first_words.push_back(toUtf8(word));
    else part += ';';
    part += frontCoded(previous_in_part, word) + " ";
    previous_in_part = word;
    // Each place is a capital letter for its weight, then how many sections
    // further than the one before it lies, less one, and nothing for the next.
    std::uint32_t after = 0;
    for (const auto& posting : postings) {
      part += static_cast<char>('A' + static_cast<int>(posting.field) * 4 + posting.impact);
      if (posting.section > after) part += number(posting.section - after, 36);
      after = posting.section + 1;
    }
    if (part.size() >= kDocsSearchPartBytes) endPart();
  }
  endPart();
  parts.emplace_back("w", script("w", json(words)));

  // The pages.
  std::vector<std::size_t> first_pages;
  for (std::size_t page = 0; page < pages_.size();) {
    first_pages.push_back(page);
    std::string data = "[";
    do {
      data += (data.size() > 1 ? "," : "") + pages_[page++];
    } while (page < pages_.size() && data.size() < kDocsSearchPartBytes);
    const std::string name = "d" + std::to_string(first_pages.size() - 1);
    parts.emplace_back(name, script(name, data + "]"));
  }

  // The table of contents.
  std::string folded, separators, unspaced;
  const auto listCharacter = [&](char32_t character) {
    std::string text;
    appendUtf8(text, character);
    const auto to = foldCharacter(character);
    if (to.kind == Kind::kUnspaced) return;
    if (to.kind == Kind::kSeparator) separators += text;
    else folded += (folded.empty() ? "" : ",") + json(text + to.text);
  };
  std::set<char32_t> listed(characters_);
  listed.insert(kAlwaysListed.begin(), kAlwaysListed.end());
  for (const char32_t character : listed) listCharacter(character);
  for (const auto& range : kUnspaced) {
    unspaced += (unspaced.empty() ? "" : ",") + number(range.first, 10) + "," + number(range.last, 10);
  }
  const auto numbers = [](const std::vector<std::size_t>& values) {
    std::string list;
    for (const auto value : values) list += (list.empty() ? "" : ",") + number(value, 10);
    return "[" + list + "]";
  };
  std::string starts;
  for (const auto& word : first_words) starts += (starts.empty() ? "" : ",") + json(word);
  std::string contents;
  for (const auto& [name, content] : parts) contents += content;
  const std::string id = sha256Hex(contents).substr(0, 12);

  std::vector<std::pair<std::string, std::string>> files;
  const std::string directory(kDocsSearchDirectory);
  files.emplace_back(std::string(kDocsSearchIndexFile),
                     script("index", "{\"id\":" + json(id) + ",\"fold\":[" + folded + "],\"separators\":" + json(separators) + ",\"unspaced\":[" +
                                         unspaced + "],\"longest\":" + std::to_string(kMaximumDocsSearchWordChars) + ",\"sections\":" +
                                         numbers(sections_per_page_) + ",\"words\":[" + starts + "],\"pages\":" + numbers(first_pages) + "}"));
  for (auto& [name, content] : parts) files.emplace_back(directory + "/" + id + "/" + name + ".js", std::move(content));
  return files;
}

}  // namespace ckgit
