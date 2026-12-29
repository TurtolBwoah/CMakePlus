// Windhover patch: writes the thin static library of `ar qcsDT` without running
// ar, whose start costs more than the work. See PATCHES.md.

#include "thin_archive.h"

#ifdef __linux__

#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace std;

namespace {

struct Mapping {
  const char* data = NULL;
  size_t size = 0;
  explicit Mapping(const string& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      return;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
      void* p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (p != MAP_FAILED) {
        data = static_cast<const char*>(p);
        size = st.st_size;
      }
    }
    close(fd);
  }
  ~Mapping() {
    if (data)
      munmap(const_cast<char*>(data), size);
  }
  bool Has(uint64_t at, uint64_t n) const { return at <= size && n <= size - at; }
};

/// Appends the names (each with its NUL) that ar lists in the index for the
/// object: the global symbols it defines. False when the object is anything
/// but a plain 64-bit ELF file, or needs ar's plugin (LTO).
bool IndexedSymbols(const Mapping& f, string* names, uint32_t* count) {
  Elf64_Ehdr eh;
  if (!f.Has(0, sizeof(eh)))
    return false;
  memcpy(&eh, f.data, sizeof(eh));
  const uint16_t one = 1;
  const unsigned char host = *reinterpret_cast<const char*>(&one) ? ELFDATA2LSB : ELFDATA2MSB;
  if (memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS64 ||
      eh.e_ident[EI_DATA] != host || eh.e_type != ET_REL || eh.e_shentsize != sizeof(Elf64_Shdr) ||
      eh.e_shoff % alignof(Elf64_Shdr) != 0 || !f.Has(eh.e_shoff, sizeof(Elf64_Shdr)))
    return false;
  const Elf64_Shdr* sections = reinterpret_cast<const Elf64_Shdr*>(f.data + eh.e_shoff);
  // Many sections: the real numbers are in the first section header.
  const uint64_t shnum = eh.e_shnum ? eh.e_shnum : sections[0].sh_size;
  const uint64_t shstrndx = eh.e_shstrndx == SHN_XINDEX ? sections[0].sh_link : eh.e_shstrndx;
  if (shnum > f.size / sizeof(Elf64_Shdr) || !f.Has(eh.e_shoff, shnum * sizeof(Elf64_Shdr)) || shstrndx >= shnum)
    return false;
  // A string table that ends in NUL, so that every name in it ends.
  const auto strings = [&](uint64_t i) {
    return i < shnum && sections[i].sh_type == SHT_STRTAB && sections[i].sh_size > 0 &&
           f.Has(sections[i].sh_offset, sections[i].sh_size) &&
           f.data[sections[i].sh_offset + sections[i].sh_size - 1] == '\0';
  };
  if (!strings(shstrndx))
    return false;
  const Elf64_Shdr* symtab = NULL;
  for (uint64_t i = 0; i < shnum; ++i) {
    if (sections[i].sh_name >= sections[shstrndx].sh_size)
      return false;
    if (strncmp(f.data + sections[shstrndx].sh_offset + sections[i].sh_name, ".gnu.lto_", 9) == 0 ||
        sections[i].sh_type == 0x6fff4c0c /* SHT_LLVM_LTO */)
      return false;
    if (sections[i].sh_type == SHT_SYMTAB)
      symtab = &sections[i];
  }
  if (!symtab)
    return true;
  if (symtab->sh_entsize != sizeof(Elf64_Sym) || symtab->sh_offset % alignof(Elf64_Sym) != 0 ||
      !f.Has(symtab->sh_offset, symtab->sh_size) || !strings(symtab->sh_link))
    return false;
  const Elf64_Sym* symbols = reinterpret_cast<const Elf64_Sym*>(f.data + symtab->sh_offset);
  const Elf64_Shdr& strtab = sections[symtab->sh_link];
  for (uint64_t i = symtab->sh_info; i < symtab->sh_size / sizeof(Elf64_Sym); ++i) {
    const Elf64_Sym& s = symbols[i];
    const int bind = ELF64_ST_BIND(s.st_info);
    if (s.st_shndx == SHN_UNDEF)
      continue;
    if ((bind != STB_GLOBAL && bind != STB_WEAK && bind != STB_GNU_UNIQUE) || s.st_name >= strtab.sh_size ||
        (s.st_shndx >= SHN_LORESERVE && s.st_shndx != SHN_ABS && s.st_shndx != SHN_COMMON && s.st_shndx != SHN_XINDEX))
      return false;
    const char* name = f.data + strtab.sh_offset + s.st_name;
    if (!*name || strchr(name, '@'))  // symbol versions: leave them to ar
      return false;
    names->append(name, strlen(name) + 1);
    ++*count;
  }
  return true;
}

/// `path` as seen from the folder of `from`; empty when that is not plain
/// (absolute paths, "..").
string RelativeTo(const string& path, const string& from) {
  const auto plain = [](const string& p) {
    return !p.empty() && p[0] != '/' && ("/" + p + "/").find("/../") == string::npos &&
           ("/" + p + "/").find("/./") == string::npos && p.find("//") == string::npos;
  };
  if (!plain(path) || !plain(from) || path.find('\n') != string::npos)
    return string();
  size_t common = 0;
  for (size_t i = 0; i < path.size() && i < from.size() && path[i] == from[i]; ++i)
    if (path[i] == '/')
      common = i + 1;
  string out;
  for (size_t i = common; i < from.size(); ++i)
    if (from[i] == '/')
      out += "../";
  return out + path.substr(common);
}

/// A member header of 60 bytes. The two tables leave the last fields as ar does.
string Header(const string& name, const char* date, const char* id, const char* mode, uint64_t size) {
  char buf[61];
  snprintf(buf, sizeof(buf), "%-16s%-12s%-6s%-6s%-8s%-10llu`\n", name.c_str(), date, id, id, mode,
           static_cast<unsigned long long>(size));
  return buf;
}

}  // namespace

bool WriteThinArchive(const string& archive, const vector<string>& objects) {
  string names, index, members;
  vector<uint32_t> counts;    // indexed symbols per object
  vector<size_t> member_at;   // of its header, within `members`
  uint32_t total = 0;
  for (size_t i = 0; i < objects.size(); ++i) {
    const string name = RelativeTo(objects[i], archive);
    const Mapping f(objects[i]);
    uint32_t count = 0;
    if (name.empty() || !f.data || f.size > 9999999999ull || !IndexedSymbols(f, &index, &count))
      return false;
    member_at.push_back(members.size());
    members += Header("/" + to_string(names.size()), "0", "0", "644", f.size);
    names += name + "/\n";
    counts.push_back(count);
    total += count;
  }
  if (total == 0)
    return false;
  if (names.size() % 2)
    names += '\n';
  if (index.size() % 2)
    index += '\0';
  const uint64_t index_size = 4 + 4ull * total + index.size();
  const uint64_t first = 8 + 60 + index_size + 60 + names.size();
  if (first + members.size() > 0x7fffffff)
    return false;
  string out = "!<thin>\n";
  out.reserve(first + members.size());
  out += Header("/", "0", "0", "0", index_size);
  const auto number = [&](uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8)
      out += static_cast<char>(v >> shift);
  };
  number(total);
  for (size_t i = 0; i < counts.size(); ++i)
    for (uint32_t k = 0; k < counts[i]; ++k)
      number(static_cast<uint32_t>(first + member_at[i]));
  out += index;
  out += Header("//", "", "", "", names.size());
  out += names;
  out += members;

  const int fd = open(archive.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
  if (fd < 0)
    return false;
  const bool ok = write(fd, out.data(), out.size()) == static_cast<ssize_t>(out.size());
  if (close(fd) == 0 && ok)
    return true;
  unlink(archive.c_str());
  return false;
}

#else

bool WriteThinArchive(const std::string&, const std::vector<std::string>&) { return false; }

#endif
