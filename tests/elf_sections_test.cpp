// Checks the section table repair applied before an unpacked ELF reaches the
// API 24 linker, which reads its dynamic dependencies through section headers.
#include <elf.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "armbat/elf32_sections.h"

namespace {

constexpr std::uint32_t kDynamicOffset = 0x100;
constexpr std::uint32_t kStringOffset = 0x200;
constexpr std::uint32_t kSymbolOffset = 0x300;
constexpr std::uint32_t kHashOffset = 0x400;
constexpr std::uint32_t kGnuHashOffset = 0x480;
constexpr std::uint32_t kSectionOffset = 0x500;
constexpr std::uint32_t kFileSize = 0x600;
constexpr std::uint32_t kStringSize = 0x40;
constexpr std::uint32_t kSymbolSize = 3 * sizeof(Elf32_Sym);
constexpr std::uint32_t kDynamicSize = 7 * sizeof(Elf32_Dyn);

int failures = 0;

void Check(bool condition, const char* what) {
    printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

template <typename T>
void Put(std::vector<unsigned char>* bytes, std::size_t offset, const T& value) {
    std::memcpy(bytes->data() + offset, &value, sizeof(T));
}

template <typename T>
T Get(const std::vector<unsigned char>& bytes, std::size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

enum class TableMode {
    None,
    Broken,
    Valid,
    Unaligned,
    UnalignedDynamic,
    GnuHashOnly,
    GnuHashInvalid,
};

std::vector<unsigned char> BuildImage(TableMode mode) {
    std::vector<unsigned char> bytes(kFileSize, 0);

    Elf32_Ehdr header{};
    std::memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = ELFCLASS32;
    header.e_ident[EI_DATA] = ELFDATA2LSB;
    header.e_ident[EI_VERSION] = EV_CURRENT;
    header.e_type = ET_DYN;
    header.e_machine = EM_ARM;
    header.e_version = EV_CURRENT;
    header.e_phoff = sizeof(Elf32_Ehdr);
    header.e_ehsize = sizeof(Elf32_Ehdr);
    header.e_phentsize = sizeof(Elf32_Phdr);
    header.e_phnum = 2;
    header.e_shentsize = sizeof(Elf32_Shdr);
    const bool table_mode = mode == TableMode::Broken || mode == TableMode::Valid ||
                            mode == TableMode::Unaligned;
    if (!table_mode) {
        header.e_shoff = 0;
        header.e_shnum = 0;
    } else {
        header.e_shoff = mode == TableMode::Unaligned ? kSectionOffset + 1 : kSectionOffset;
        header.e_shnum = 4;
    }
    Put(&bytes, 0, header);

    const std::uint32_t dynamic_offset =
        mode == TableMode::UnalignedDynamic ? kDynamicOffset + 1 : kDynamicOffset;
    Elf32_Phdr load{};
    load.p_type = PT_LOAD;
    load.p_offset = 0;
    load.p_vaddr = 0;
    load.p_filesz = kFileSize;
    load.p_memsz = kFileSize;
    load.p_flags = PF_R | PF_W;
    Put(&bytes, sizeof(Elf32_Ehdr), load);

    Elf32_Phdr dynamic{};
    dynamic.p_type = PT_DYNAMIC;
    dynamic.p_offset = dynamic_offset;
    dynamic.p_vaddr = dynamic_offset;
    dynamic.p_filesz = kDynamicSize;
    dynamic.p_memsz = kDynamicSize;
    dynamic.p_flags = PF_R | PF_W;
    Put(&bytes, sizeof(Elf32_Ehdr) + sizeof(Elf32_Phdr), dynamic);

    const std::string strings = "liblog.so";
    std::memcpy(bytes.data() + kStringOffset + 1, strings.c_str(), strings.size());
    const bool gnu_hash =
        mode == TableMode::GnuHashOnly || mode == TableMode::GnuHashInvalid;
    const Elf32_Sword hash_tag = gnu_hash ? DT_GNU_HASH : DT_HASH;
    const Elf32_Word hash_value = gnu_hash ? kGnuHashOffset : kHashOffset;
    Elf32_Dyn entries[7]{};
    entries[0].d_tag = DT_NEEDED;
    entries[0].d_un.d_val = 1;
    entries[1].d_tag = DT_STRTAB;
    entries[1].d_un.d_val = kStringOffset;
    entries[2].d_tag = DT_STRSZ;
    entries[2].d_un.d_val = kStringSize;
    entries[3].d_tag = DT_SYMTAB;
    entries[3].d_un.d_val = kSymbolOffset;
    entries[4].d_tag = DT_SYMENT;
    entries[4].d_un.d_val = sizeof(Elf32_Sym);
    entries[5].d_tag = hash_tag;
    entries[5].d_un.d_val = hash_value;
    entries[6].d_tag = DT_NULL;
    for (std::size_t index = 0; index < 7; ++index) {
        Put(&bytes, dynamic_offset + index * sizeof(Elf32_Dyn), entries[index]);
    }

    Elf32_Sym local_symbol{};
    local_symbol.st_name = 1;
    local_symbol.st_info = ELF32_ST_INFO(STB_LOCAL, STT_OBJECT);
    local_symbol.st_shndx = 1;
    Put(&bytes, kSymbolOffset + sizeof(Elf32_Sym), local_symbol);

    Elf32_Sym global_symbol{};
    global_symbol.st_name = 1;
    global_symbol.st_info = ELF32_ST_INFO(STB_GLOBAL, STT_FUNC);
    global_symbol.st_shndx = 1;
    Put(&bytes, kSymbolOffset + 2 * sizeof(Elf32_Sym), global_symbol);

    if (gnu_hash) {
        const bool invalid = mode == TableMode::GnuHashInvalid;
        const std::uint32_t gnu_header[4] = {1, invalid ? 0xFFFFFFFFu : 2, 1, 5};
        Put(&bytes, kGnuHashOffset, gnu_header);
        const std::uint32_t bloom = 0;
        Put(&bytes, kGnuHashOffset + 16, bloom);
        const std::uint32_t bucket = invalid ? 0xFFFFFFFFu : 2;
        Put(&bytes, kGnuHashOffset + 20, bucket);
        const std::uint32_t chain = 1;
        Put(&bytes, kGnuHashOffset + 24, chain);
    } else {
        const std::uint32_t hash[2] = {1, 3};
        Put(&bytes, kHashOffset, hash);
    }

    if (table_mode) {
        const std::size_t table =
            mode == TableMode::Unaligned ? kSectionOffset + 1 : kSectionOffset;
        Elf32_Shdr dynamic_section{};
        dynamic_section.sh_type = SHT_DYNAMIC;
        dynamic_section.sh_size = kDynamicSize;
        dynamic_section.sh_link = 2;
        dynamic_section.sh_entsize = sizeof(Elf32_Dyn);
        if (mode == TableMode::Valid || mode == TableMode::Unaligned) {
            dynamic_section.sh_offset = kDynamicOffset;
            dynamic_section.sh_addr = kDynamicOffset;
        }
        Put(&bytes, table + sizeof(Elf32_Shdr), dynamic_section);

        Elf32_Shdr strings_section{};
        strings_section.sh_type = SHT_STRTAB;
        strings_section.sh_size = kStringSize;
        if (mode == TableMode::Valid || mode == TableMode::Unaligned) {
            strings_section.sh_offset = kStringOffset;
            strings_section.sh_addr = kStringOffset;
        }
        Put(&bytes, table + 2 * sizeof(Elf32_Shdr), strings_section);

        Elf32_Shdr symbols_section{};
        symbols_section.sh_type = SHT_DYNSYM;
        symbols_section.sh_size = kSymbolSize;
        symbols_section.sh_link = 2;
        symbols_section.sh_entsize = sizeof(Elf32_Sym);
        if (mode == TableMode::Valid || mode == TableMode::Unaligned) {
            symbols_section.sh_offset = kSymbolOffset;
            symbols_section.sh_addr = kSymbolOffset;
        }
        Put(&bytes, table + 3 * sizeof(Elf32_Shdr), symbols_section);
    }
    return bytes;
}

void CheckRepaired(const std::vector<unsigned char>& original,
                   const std::vector<unsigned char>& repaired) {
    const Elf32_Ehdr header = Get<Elf32_Ehdr>(repaired, 0);
    const std::uint32_t section_offset =
        (static_cast<std::uint32_t>(original.size()) + 3) & ~std::uint32_t(3);
    Check(header.e_shoff == section_offset, "repair appends the section table");
    Check(header.e_shentsize == sizeof(Elf32_Shdr) && header.e_shnum == 4,
          "repair writes four section headers");
    Check(header.e_shstrndx == SHN_UNDEF, "repair leaves section names absent");
    Check(repaired.size() == section_offset + 4 * sizeof(Elf32_Shdr),
          "repair appends only the section table");

    const Elf32_Shdr dynamic =
        Get<Elf32_Shdr>(repaired, section_offset + sizeof(Elf32_Shdr));
    Check(dynamic.sh_type == SHT_DYNAMIC && dynamic.sh_offset == kDynamicOffset &&
              dynamic.sh_size == kDynamicSize && dynamic.sh_addr == kDynamicOffset &&
              dynamic.sh_link == 2 && dynamic.sh_entsize == sizeof(Elf32_Dyn),
          "dynamic section points at PT_DYNAMIC");

    const Elf32_Shdr strings =
        Get<Elf32_Shdr>(repaired, section_offset + 2 * sizeof(Elf32_Shdr));
    Check(strings.sh_type == SHT_STRTAB && strings.sh_offset == kStringOffset &&
              strings.sh_size == kStringSize && strings.sh_addr == kStringOffset,
          "string table section points at DT_STRTAB");

    const Elf32_Shdr symbols =
        Get<Elf32_Shdr>(repaired, section_offset + 3 * sizeof(Elf32_Shdr));
    Check(symbols.sh_type == SHT_DYNSYM && symbols.sh_offset == kSymbolOffset &&
              symbols.sh_size == kSymbolSize && symbols.sh_addr == kSymbolOffset &&
              symbols.sh_link == 2 && symbols.sh_info == 2 &&
              symbols.sh_entsize == sizeof(Elf32_Sym),
          "symbol table section points at DT_SYMTAB with its strtab");

    std::vector<unsigned char> second = repaired;
    Check(!armbat::RepairElf32SectionHeaders(&second) && second == repaired,
          "repaired image needs no second repair");
}

}  // namespace

int main() {
    printf("broken section offsets\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::Broken);
        const std::vector<unsigned char> original = image;
        Check(armbat::RepairElf32SectionHeaders(&image), "broken table is repaired");
        CheckRepaired(original, image);
    }

    printf("missing section table\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::None);
        const std::vector<unsigned char> original = image;
        Check(armbat::RepairElf32SectionHeaders(&image), "missing table is repaired");
        CheckRepaired(original, image);
    }

    printf("valid section table\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::Valid);
        const std::vector<unsigned char> original = image;
        Check(!armbat::RepairElf32SectionHeaders(&image) && image == original,
              "valid table stays untouched");
    }

    printf("unaligned section table\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::Unaligned);
        const std::vector<unsigned char> original = image;
        Check(armbat::RepairElf32SectionHeaders(&image), "unaligned table is repaired");
        CheckRepaired(original, image);
    }

    printf("unaligned dynamic table\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::UnalignedDynamic);
        const std::vector<unsigned char> original = image;
        Check(armbat::RepairElf32SectionHeaders(&image), "unaligned dynamic is repaired");
        const Elf32_Ehdr header = Get<Elf32_Ehdr>(image, 0);
        const Elf32_Shdr dynamic =
            Get<Elf32_Shdr>(image, header.e_shoff + sizeof(Elf32_Shdr));
        Check(dynamic.sh_offset % alignof(Elf32_Dyn) == 0 &&
                  dynamic.sh_offset != kDynamicOffset + 1,
              "dynamic section uses an aligned appended copy");
        Check(std::memcmp(image.data() + dynamic.sh_offset,
                          original.data() + kDynamicOffset + 1,
                          kDynamicSize) == 0,
              "appended dynamic table keeps its entries");
        std::vector<unsigned char> second = image;
        Check(!armbat::RepairElf32SectionHeaders(&second) && second == image,
              "unaligned dynamic is repaired only once");
    }

    printf("GNU hash only\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::GnuHashOnly);
        Check(armbat::RepairElf32SectionHeaders(&image), "GNU hash image is repaired");
        const Elf32_Ehdr header = Get<Elf32_Ehdr>(image, 0);
        Check(header.e_shnum == 4, "GNU hash symbol table is added");
        const Elf32_Shdr symbols =
            Get<Elf32_Shdr>(image, header.e_shoff + 3 * sizeof(Elf32_Shdr));
        Check(symbols.sh_type == SHT_DYNSYM && symbols.sh_size == kSymbolSize &&
                  symbols.sh_info == 2,
              "GNU hash symbol count is derived");
        std::vector<unsigned char> second = image;
        Check(!armbat::RepairElf32SectionHeaders(&second) && second == image,
              "GNU hash image is repaired only once");
    }

    printf("invalid GNU hash\n");
    {
        std::vector<unsigned char> image = BuildImage(TableMode::GnuHashInvalid);
        Check(armbat::RepairElf32SectionHeaders(&image), "invalid GNU hash still repairs");
        const Elf32_Ehdr header = Get<Elf32_Ehdr>(image, 0);
        Check(header.e_shnum == 3, "wrapping GNU hash symbol count is rejected");
        std::vector<unsigned char> second = image;
        Check(!armbat::RepairElf32SectionHeaders(&second) && second == image,
              "invalid GNU hash image is repaired only once");
    }

    printf("unusable image\n");
    {
        std::vector<unsigned char> image(64, 0);
        const std::vector<unsigned char> original = image;
        Check(!armbat::RepairElf32SectionHeaders(&image) && image == original,
              "non-ELF image is left untouched");
    }

    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
