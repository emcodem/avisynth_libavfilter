// Gives the FFmpeg DLLs names of our own (avfilter-12.dll -> avs_avfilter-12.dll).
//
// Windows knows DLLs by their file name: in a program that has loaded another avfilter-12.dll the plugin would get that
// one. The new names are longer, so they go into a new section of each file, and the import tables point there.
//
//   private_dlls <prefix> <plugin.dll> <ffmpeg.dll>...
// The plugin is changed in place; the FFmpeg DLLs are copied next to it under their new names.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Names = std::map<std::string, std::string>;  // old (lower case) -> new

static std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return s;
}

class Image {
 public:
  explicit Image(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    d_.assign(std::istreambuf_iterator<char>(f), {});
    const auto* dos = at<IMAGE_DOS_HEADER>(0);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) bad("not a DLL");
    nt_ = dos->e_lfanew;
    if (nt()->Signature != IMAGE_NT_SIGNATURE || nt()->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      bad("not a 64-bit DLL");
    if (dir(IMAGE_DIRECTORY_ENTRY_SECURITY).Size) bad("signed: the signature would become invalid");
    if (dir(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT).Size) bad("delay-loaded imports are not supported");
  }

  // returns the number of changed names
  int rename(const Names& names) {
    std::vector<std::pair<size_t, std::string>> todo;  // file offset of the name's RVA, new name
    const auto look = [&](size_t field) {
      const auto n = names.find(lower(text(offset(*at<DWORD>(field)))));
      if (n != names.end()) todo.push_back({field, n->second});
    };
    if (const DWORD rva = dir(IMAGE_DIRECTORY_ENTRY_IMPORT).VirtualAddress)
      for (size_t o = offset(rva); at<IMAGE_IMPORT_DESCRIPTOR>(o)->Name; o += sizeof(IMAGE_IMPORT_DESCRIPTOR))
        look(o + offsetof(IMAGE_IMPORT_DESCRIPTOR, Name));
    if (const DWORD rva = dir(IMAGE_DIRECTORY_ENTRY_EXPORT).VirtualAddress)  // its own name
      look(offset(rva) + offsetof(IMAGE_EXPORT_DIRECTORY, Name));
    if (todo.empty()) return 0;

    std::string block;
    std::vector<DWORD> pos;
    for (const auto& t : todo) {
      pos.push_back(static_cast<DWORD>(block.size()));
      block += t.second + '\0';
    }
    const DWORD rva = add_section(block);
    for (size_t i = 0; i < todo.size(); ++i) *at<DWORD>(todo[i].first) = rva + pos[i];
    dir(IMAGE_DIRECTORY_ENTRY_BOUND_IMPORT) = {};
    nt()->OptionalHeader.CheckSum = 0;  // (only drivers need it)
    return static_cast<int>(todo.size());
  }

  void save(const fs::path& p) const {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(d_.data(), static_cast<std::streamsize>(d_.size()));
    f.close();
    if (!f) throw std::runtime_error("cannot write " + p.string() + " (is it in use?)");
  }

 private:
  [[noreturn]] static void bad(const char* s) { throw std::runtime_error(s); }
  template <class T>
  T* at(size_t o) {
    if (o > d_.size() || d_.size() - o < sizeof(T)) bad("damaged file");
    return reinterpret_cast<T*>(d_.data() + o);
  }
  IMAGE_NT_HEADERS64* nt() { return at<IMAGE_NT_HEADERS64>(nt_); }
  IMAGE_DATA_DIRECTORY& dir(int i) { return nt()->OptionalHeader.DataDirectory[i]; }
  size_t section(int i) {
    return nt_ + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt()->FileHeader.SizeOfOptionalHeader +
           i * sizeof(IMAGE_SECTION_HEADER);
  }
  size_t offset(DWORD rva) {
    for (int i = 0; i < nt()->FileHeader.NumberOfSections; ++i) {
      const auto* s = at<IMAGE_SECTION_HEADER>(section(i));
      if (rva >= s->VirtualAddress && rva - s->VirtualAddress < s->SizeOfRawData)
        return s->PointerToRawData + (rva - s->VirtualAddress);
    }
    bad("damaged file");
  }
  std::string text(size_t o) {
    const size_t e = std::find(d_.begin() + static_cast<ptrdiff_t>(o), d_.end(), '\0') - d_.begin();
    return std::string(d_.data() + o, e - o);
  }
  DWORD add_section(const std::string& data) {
    const int n = nt()->FileHeader.NumberOfSections;
    const DWORD file = nt()->OptionalHeader.FileAlignment, mem = nt()->OptionalHeader.SectionAlignment;
    const auto up = [](size_t v, DWORD a) { return static_cast<DWORD>((v + a - 1) / a * a); };
    size_t first = d_.size();
    for (int i = 0; i < n; ++i)
      if (const auto* s = at<IMAGE_SECTION_HEADER>(section(i)); s->PointerToRawData)
        first = std::min<size_t>(first, s->PointerToRawData);
    if (section(n + 1) > first) bad("no room for another section");
    IMAGE_SECTION_HEADER s{};
    std::memcpy(s.Name, ".names", 6);
    s.Misc.VirtualSize = static_cast<DWORD>(data.size());
    s.VirtualAddress = up(nt()->OptionalHeader.SizeOfImage, mem);
    s.SizeOfRawData = up(data.size(), file);
    s.PointerToRawData = up(d_.size(), file);
    s.Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
    d_.resize(static_cast<size_t>(s.PointerToRawData) + s.SizeOfRawData);
    std::memcpy(d_.data() + s.PointerToRawData, data.data(), data.size());
    *at<IMAGE_SECTION_HEADER>(section(n)) = s;
    nt()->FileHeader.NumberOfSections++;
    nt()->OptionalHeader.SizeOfInitializedData += s.SizeOfRawData;
    nt()->OptionalHeader.SizeOfImage = up(static_cast<size_t>(s.VirtualAddress) + s.Misc.VirtualSize, mem);
    return s.VirtualAddress;
  }

  std::vector<char> d_;
  size_t nt_ = 0;
};

int main(int argc, char** argv) {
  if (argc < 4) return std::fprintf(stderr, "usage: private_dlls <prefix> <plugin.dll> <ffmpeg.dll>...\n"), 2;
  fs::path now;
  try {
    const std::string prefix = argv[1];
    const fs::path plugin = argv[2];
    Names names;
    for (int i = 3; i < argc; ++i) {
      const std::string n = fs::path(argv[i]).filename().string();
      names[lower(n)] = prefix + n;
    }
    for (int i = 3; i < argc; ++i) {
      now = argv[i];
      Image img(now);
      if (!img.rename(names)) throw std::runtime_error("no name to change");
      img.save(plugin.parent_path() / (prefix + now.filename().string()));
    }
    now = plugin;
    Image img(plugin);
    if (!img.rename(names)) throw std::runtime_error("it does not import FFmpeg");
    img.save(plugin);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "private_dlls: %s: %s\n", now.string().c_str(), e.what());
    return 1;
  }
  return 0;
}
