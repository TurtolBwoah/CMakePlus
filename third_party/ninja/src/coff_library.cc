// Windhover patch: writes a static library of COFF objects without running
// lib.exe, whose start costs more than the work. See PATCHES.md.

#include "coff_library.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <map>

using namespace std;

namespace {

uint32_t Number(const string& s, size_t at, int bytes) {
  uint32_t v = 0;
  for (int i = bytes; i-- > 0;)
    v = v << 8 | static_cast<unsigned char>(s[at + i]);
  return v;
}

/// Appends the external symbols that the object defines. False when it is
/// anything but a plain x64 or ARM64 object.
bool DefinedSymbols(const string& o, vector<string>* names, uint32_t* stamp) {
  const size_t kHeader = 20, kBigHeader = 56;
  if (o.size() < kBigHeader)
    return false;
  // /bigobj: another header, and symbols with 32-bit section numbers. The
  // class id tells it from import objects and /GL objects.
  static const unsigned char kBigId[16] = {0xc7, 0xa1, 0xba, 0xd1, 0xee, 0xba, 0xa9, 0x4b,
                                           0xaf, 0x20, 0xfa, 0xf6, 0x6a, 0xa4, 0xdc, 0xb8};
  const bool big = Number(o, 0, 2) == 0 && Number(o, 2, 2) == 0xffff;
  if (big && (Number(o, 4, 2) < 2 || memcmp(o.data() + 12, kBigId, 16) != 0))
    return false;
  const uint32_t machine = Number(o, big ? 6 : 0, 2);
  if (machine != 0x8664 && machine != 0xaa64)
    return false;
  *stamp = Number(o, big ? 8 : 4, 4);
  const uint32_t sections = big ? Number(o, 44, 4) : Number(o, 2, 2);
  const uint64_t symbols = Number(o, big ? 48 : 8, 4), count = Number(o, big ? 52 : 12, 4);
  if (!big && Number(o, 16, 2) != 0)
    return false;  // an optional header: not an object
  const size_t kSection = 40, first = big ? kBigHeader : kHeader;
  if (sections > (o.size() - first) / kSection)
    return false;
  for (uint32_t i = 0; i < sections; ++i)
    if (o.compare(first + i * kSection, 8, ".llvm.lt") == 0)
      return false;  // -ffat-lto-objects
  const size_t size = big ? 20 : 18;
  const uint64_t strings = symbols + count * size;
  if (count == 0)
    return true;
  if (strings + 4 > o.size())
    return false;
  const uint64_t end = strings + Number(o, strings, 4);
  if (end > o.size())
    return false;
  for (uint64_t i = 0; i < count; ++i) {
    const size_t at = symbols + i * size;
    const uint32_t value = Number(o, at + 8, 4);
    const int32_t section = big ? static_cast<int32_t>(Number(o, at + 12, 4))
                                : static_cast<int16_t>(Number(o, at + 12, 2));
    const int kind = static_cast<unsigned char>(o[at + size - 2]);
    // IMAGE_SYM_CLASS_WEAK_EXTERNAL defines the symbol only as an alias
    // (IMAGE_WEAK_EXTERN_SEARCH_ALIAS); MSVC's `??_E` ones are references.
    const bool weak = kind == 105 && i + 1 < count && Number(o, at + size + 4, 4) == 3;
    // External and not undefined; without a section but with a value: common.
    if (weak || (kind == 2 && (section != 0 || value != 0))) {
      string name;
      if (Number(o, at, 4) != 0) {
        name = o.substr(at, 8);
        name.resize(strlen(name.c_str()));
      } else {
        const uint64_t from = strings + Number(o, at + 4, 4);
        const size_t nul = from < end ? o.find('\0', from) : string::npos;
        if (nul == string::npos || nul >= end)
          return false;
        name = o.substr(from, nul - from);
      }
      if (name.empty())
        return false;
      names->push_back(name);
    }
    i += static_cast<unsigned char>(o[at + size - 1]);  // auxiliary records
  }
  return true;
}

void Little(string* out, uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i)
    out->push_back(static_cast<char>(v >> (8 * i)));
}

void Member(string* out, const string& name, const char* mode, uint32_t date, const string& data) {
  char header[61];
  snprintf(header, sizeof(header), "%-16s%-12u%-6s%-6s%-8s%-10u`\n", name.c_str(), date, "", "", mode,
           static_cast<unsigned>(data.size()));
  *out += header;
  *out += data;
  if (data.size() % 2)
    *out += '\n';
}

bool ReadAll(const string& path, size_t limit, string* out) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f)
    return false;
  bool ok = fseek(f, 0, SEEK_END) == 0;
  const long size = ok ? ftell(f) : -1;
  ok = size >= 0 && static_cast<size_t>(size) <= limit && fseek(f, 0, SEEK_SET) == 0;
  if (ok) {
    out->resize(size);
    ok = size == 0 || fread(&(*out)[0], 1, size, f) == static_cast<size_t>(size);
  }
  fclose(f);
  return ok;
}

}  // namespace

bool WriteCoffLibrary(const string& library, const vector<string>& inputs) {
  // lib.exe puts the last object first.
  const vector<string> objects(inputs.rbegin(), inputs.rend());
  // Larger ones would hold up the other commands.
  const size_t kMaxBytes = 32 << 20;
  size_t total = 0;
  vector<string> contents(objects.size());
  vector<uint32_t> stamps(objects.size());
  vector<string> index;           // each name once, in the order of the members
  vector<uint32_t> owner;         // its member
  map<string, uint32_t> sorted;   // the same
  string long_names;
  vector<string> names;
  for (uint32_t i = 0; i < objects.size(); ++i) {
    vector<string> defined;
    if (!ReadAll(objects[i], kMaxBytes - total, &contents[i]) || !DefinedSymbols(contents[i], &defined, &stamps[i]))
      return false;
    total += contents[i].size();
    for (size_t k = 0; k < defined.size(); ++k)
      if (sorted.insert(make_pair(defined[k], i)).second) {
        index.push_back(defined[k]);
        owner.push_back(i);
      }
    if (objects[i].size() < 16) {
      names.push_back(objects[i] + "/");
    } else {
      names.push_back("/" + to_string(long_names.size()));
      long_names += objects[i];
      long_names += '\0';
    }
  }
  if (objects.empty() || objects.size() > 0xffff)
    return false;

  size_t text = 0;
  for (size_t i = 0; i < index.size(); ++i)
    text += index[i].size() + 1;
  const auto member_size = [](size_t data) { return 60 + data + data % 2; };
  size_t at = 8 + member_size(4 + 4 * index.size() + text) +
              member_size(4 + 4 * objects.size() + 4 + 2 * index.size() + text) +
              (long_names.empty() ? 0 : member_size(long_names.size()));
  vector<uint32_t> offsets;
  for (size_t i = 0; i < contents.size(); ++i) {
    offsets.push_back(static_cast<uint32_t>(at));
    at += member_size(contents[i].size());
  }

  // Two indexes of the same names: by member with big-endian numbers, and by name.
  string by_member, by_name;
  const auto big = [&](uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8)
      by_member.push_back(static_cast<char>(v >> shift));
  };
  big(static_cast<uint32_t>(index.size()));
  for (size_t i = 0; i < owner.size(); ++i)
    big(offsets[owner[i]]);
  for (size_t i = 0; i < index.size(); ++i)
    by_member.append(index[i].c_str(), index[i].size() + 1);
  Little(&by_name, static_cast<uint32_t>(offsets.size()), 4);
  for (size_t i = 0; i < offsets.size(); ++i)
    Little(&by_name, offsets[i], 4);
  Little(&by_name, static_cast<uint32_t>(sorted.size()), 4);
  for (map<string, uint32_t>::const_iterator s = sorted.begin(); s != sorted.end(); ++s)
    Little(&by_name, s->second + 1, 2);
  for (map<string, uint32_t>::const_iterator s = sorted.begin(); s != sorted.end(); ++s)
    by_name.append(s->first.c_str(), s->first.size() + 1);

  string out = "!<arch>\n";
  out.reserve(at);
  Member(&out, "/", "0", 0, by_member);
  Member(&out, "/", "0", 0, by_name);
  if (!long_names.empty())
    Member(&out, "//", "0", 0, long_names);
  for (size_t i = 0; i < contents.size(); ++i)
    Member(&out, names[i], "100666", stamps[i], contents[i]);  // dates as lib.exe writes them

  FILE* f = fopen(library.c_str(), "wb");
  if (!f)
    return false;
  const bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
  if (fclose(f) == 0 && ok)
    return true;
  remove(library.c_str());
  return false;
}
