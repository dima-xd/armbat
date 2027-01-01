#include "armbat/elf32_sections.h"

#include <cstdint>
#include <cstring>

#include <elf.h>

#ifndef DT_GNU_HASH
#    define DT_GNU_HASH 0x6ffffef5
#endif

namespace armbat {
namespace {

bool RangeOk(std::uint64_t offset, std::uint64_t length, std::size_t size) {
    return offset <= size && length <= size - offset;
}

std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

template <typename T>
bool ReadAt(const std::vector<unsigned char>& image, std::uint64_t offset, T* value) {
    if (!RangeOk(offset, sizeof(T), image.size())) {
        return false;
    }
    std::memcpy(value, image.data() + offset, sizeof(T));
    return true;
}

template <typename T>
void WriteAt(std::vector<unsigned char>* image, std::uint64_t offset, const T& value) {
    std::memcpy(image->data() + offset, &value, sizeof(T));
}

bool MapAddress(const std::vector<unsigned char>& image, const Elf32_Ehdr& header,
                std::uint32_t address, std::uint64_t length, std::uint64_t* offset) {
    for (std::size_t index = 0; index < header.e_phnum; ++index) {
        Elf32_Phdr program{};
        if (!ReadAt(image, header.e_phoff + index * sizeof(Elf32_Phdr), &program) ||
            program.p_type != PT_LOAD || address < program.p_vaddr) {
            continue;
        }
        const std::uint64_t delta =
            std::uint64_t(address) - std::uint64_t(program.p_vaddr);
        if (delta >= program.p_filesz) {
            continue;
        }
        if (length > std::uint64_t(program.p_filesz) - delta) {
            return false;
        }
        const std::uint64_t file_offset = std::uint64_t(program.p_offset) + delta;
        if (!RangeOk(file_offset, length, image.size())) {
            return false;
        }
        *offset = file_offset;
        return true;
    }
    return false;
}

bool GnuHashSymbolCount(const std::vector<unsigned char>& image, const Elf32_Ehdr& header,
                        std::uint32_t hash_address, std::uint32_t* count) {
    constexpr std::uint32_t kMaxSymbols = 0x200000;
    std::uint64_t hash_offset = 0;
    if (!MapAddress(image, header, hash_address, 16, &hash_offset)) {
        return false;
    }
    std::uint32_t words[4]{};
    std::memcpy(words, image.data() + hash_offset, sizeof(words));
    const std::uint32_t buckets = words[0];
    const std::uint32_t symbol_offset = words[1];
    const std::uint32_t bloom_size = words[2];
    if (buckets == 0 || buckets > kMaxSymbols || bloom_size > kMaxSymbols) {
        return false;
    }
    const std::uint64_t buckets_address =
        std::uint64_t(hash_address) + 16 + std::uint64_t(bloom_size) * 4;
    if (buckets_address > 0xFFFFFFFFull) {
        return false;
    }
    std::uint64_t buckets_offset = 0;
    if (!MapAddress(image, header, static_cast<std::uint32_t>(buckets_address),
                    std::uint64_t(buckets) * 4, &buckets_offset)) {
        return false;
    }
    std::uint32_t last = 0;
    for (std::uint32_t index = 0; index < buckets; ++index) {
        std::uint32_t bucket = 0;
        std::memcpy(&bucket, image.data() + buckets_offset + std::uint64_t(index) * 4, 4);
        if (bucket > last) {
            last = bucket;
        }
    }
    if (symbol_offset > kMaxSymbols || last > kMaxSymbols) {
        return false;
    }
    if (last < symbol_offset) {
        if (symbol_offset == 0) {
            return false;
        }
        *count = symbol_offset;
        return true;
    }
    const std::uint64_t chain_address =
        buckets_address + std::uint64_t(buckets) * 4;
    if (chain_address > 0xFFFFFFFFull) {
        return false;
    }
    std::uint32_t index = last;
    for (;;) {
        if (index - symbol_offset > kMaxSymbols) {
            return false;
        }
        const std::uint64_t entry =
            chain_address + std::uint64_t(index - symbol_offset) * 4;
        if (entry > 0xFFFFFFFFull) {
            return false;
        }
        std::uint64_t chain_offset = 0;
        if (!MapAddress(image, header, static_cast<std::uint32_t>(entry), 4, &chain_offset)) {
            return false;
        }
        std::uint32_t chain = 0;
        std::memcpy(&chain, image.data() + chain_offset, 4);
        ++index;
        if ((chain & 1) != 0) {
            break;
        }
        if (index > kMaxSymbols) {
            return false;
        }
    }
    if (index == 0 || index > kMaxSymbols) {
        return false;
    }
    *count = index;
    return true;
}

bool SectionTableUsable(const std::vector<unsigned char>& image, const Elf32_Ehdr& header,
                        const Elf32_Phdr& dynamic, std::uint32_t string_offset,
                        std::uint32_t string_size) {
    if (header.e_shnum == 0 || header.e_shentsize != sizeof(Elf32_Shdr) ||
        header.e_shoff % alignof(Elf32_Shdr) != 0 ||
        !RangeOk(header.e_shoff, std::uint64_t(header.e_shnum) * sizeof(Elf32_Shdr),
                 image.size())) {
        return false;
    }
    bool found = false;
    Elf32_Shdr dynamic_section{};
    for (std::size_t index = 0; index < header.e_shnum; ++index) {
        Elf32_Shdr section{};
        if (!ReadAt(image, header.e_shoff + index * sizeof(Elf32_Shdr), &section)) {
            return false;
        }
        if (section.sh_type == SHT_DYNAMIC) {
            dynamic_section = section;
            found = true;
            break;
        }
    }
    if (!found || dynamic_section.sh_size != dynamic.p_filesz ||
        dynamic_section.sh_offset % alignof(Elf32_Dyn) != 0 ||
        dynamic_section.sh_link >= header.e_shnum ||
        !RangeOk(dynamic_section.sh_offset, dynamic_section.sh_size, image.size())) {
        return false;
    }
    const bool same_table =
        dynamic_section.sh_offset == dynamic.p_offset ||
        (dynamic.p_offset % alignof(Elf32_Dyn) != 0 &&
         std::memcmp(image.data() + dynamic.p_offset,
                     image.data() + dynamic_section.sh_offset,
                     dynamic.p_filesz) == 0);
    if (!same_table) {
        return false;
    }
    Elf32_Shdr strings_section{};
    if (!ReadAt(image, header.e_shoff + dynamic_section.sh_link * sizeof(Elf32_Shdr),
                &strings_section)) {
        return false;
    }
    return strings_section.sh_type == SHT_STRTAB &&
           strings_section.sh_offset == string_offset &&
           strings_section.sh_size == string_size;
}

}  // namespace

bool RepairElf32SectionHeaders(std::vector<unsigned char>* image) {
    if (image == nullptr) {
        return false;
    }
    const std::vector<unsigned char>& bytes = *image;
    Elf32_Ehdr header{};
    if (!ReadAt(bytes, 0, &header) || std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 ||
        header.e_ident[EI_CLASS] != ELFCLASS32 || header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_phentsize != sizeof(Elf32_Phdr) || header.e_phnum == 0 ||
        !RangeOk(header.e_phoff, std::uint64_t(header.e_phnum) * sizeof(Elf32_Phdr),
                 bytes.size())) {
        return false;
    }

    Elf32_Phdr dynamic{};
    bool has_dynamic = false;
    for (std::size_t index = 0; index < header.e_phnum; ++index) {
        Elf32_Phdr program{};
        if (!ReadAt(bytes, header.e_phoff + index * sizeof(Elf32_Phdr), &program)) {
            return false;
        }
        if (program.p_type == PT_DYNAMIC && program.p_filesz != 0) {
            dynamic = program;
            has_dynamic = true;
            break;
        }
    }
    if (!has_dynamic || !RangeOk(dynamic.p_offset, dynamic.p_filesz, bytes.size())) {
        return false;
    }

    std::uint32_t string_address = 0;
    std::uint32_t string_size = 0;
    std::uint32_t symbol_address = 0;
    std::uint32_t hash_address = 0;
    std::uint32_t gnu_hash_address = 0;
    std::uint32_t symbol_size = sizeof(Elf32_Sym);
    bool has_string_address = false;
    bool has_string_size = false;
    bool has_symbol_address = false;
    bool has_hash = false;
    bool has_gnu_hash = false;
    bool terminated = false;
    const std::size_t dynamic_count = dynamic.p_filesz / sizeof(Elf32_Dyn);
    for (std::size_t index = 0; index < dynamic_count; ++index) {
        Elf32_Dyn entry{};
        if (!ReadAt(bytes, dynamic.p_offset + index * sizeof(Elf32_Dyn), &entry)) {
            return false;
        }
        if (entry.d_tag == DT_NULL) {
            terminated = true;
            break;
        }
        if (entry.d_tag == DT_STRTAB) {
            string_address = entry.d_un.d_ptr;
            has_string_address = true;
        } else if (entry.d_tag == DT_STRSZ) {
            string_size = entry.d_un.d_val;
            has_string_size = true;
        } else if (entry.d_tag == DT_SYMTAB) {
            symbol_address = entry.d_un.d_ptr;
            has_symbol_address = true;
        } else if (entry.d_tag == DT_SYMENT) {
            symbol_size = entry.d_un.d_val;
        } else if (entry.d_tag == DT_HASH) {
            hash_address = entry.d_un.d_ptr;
            has_hash = true;
        } else if (entry.d_tag == DT_GNU_HASH) {
            gnu_hash_address = entry.d_un.d_ptr;
            has_gnu_hash = true;
        }
    }
    if (!terminated || !has_string_address || !has_string_size || string_address == 0 ||
        string_size == 0) {
        return false;
    }
    std::uint64_t string_offset = 0;
    if (!MapAddress(bytes, header, string_address, string_size, &string_offset)) {
        return false;
    }
    if (SectionTableUsable(bytes, header, dynamic, static_cast<std::uint32_t>(string_offset),
                           string_size)) {
        return false;
    }

    bool has_symbols = false;
    std::uint32_t symbol_count = 0;
    std::uint32_t first_global_symbol = 0;
    std::uint64_t symbol_offset = 0;
    if (has_symbol_address && symbol_size == sizeof(Elf32_Sym)) {
        bool known_count = false;
        if (has_hash) {
            std::uint64_t hash_offset = 0;
            if (MapAddress(bytes, header, hash_address, 8, &hash_offset)) {
                std::uint32_t header_words[2]{};
                std::memcpy(header_words, bytes.data() + hash_offset, sizeof(header_words));
                const std::uint32_t count = header_words[1];
                if (count != 0 && count <= 0x200000) {
                    symbol_count = count;
                    known_count = true;
                }
            }
        }
        if (!known_count && has_gnu_hash) {
            std::uint32_t count = 0;
            if (GnuHashSymbolCount(bytes, header, gnu_hash_address, &count)) {
                symbol_count = count;
                known_count = true;
            }
        }
        if (known_count &&
            MapAddress(bytes, header, symbol_address,
                       std::uint64_t(symbol_count) * symbol_size, &symbol_offset)) {
            has_symbols = true;
            first_global_symbol = symbol_count;
            for (std::uint32_t index = 0; index < symbol_count; ++index) {
                Elf32_Sym symbol{};
                std::memcpy(&symbol,
                            bytes.data() + symbol_offset +
                                std::uint64_t(index) * symbol_size,
                            sizeof(Elf32_Sym));
                if (ELF32_ST_BIND(symbol.st_info) != STB_LOCAL) {
                    first_global_symbol = index;
                    break;
                }
            }
        }
    }

    const std::size_t section_count = has_symbols ? 4 : 3;
    const std::uint64_t dynamic_alignment = alignof(Elf32_Dyn);
    const std::uint64_t section_alignment = alignof(Elf32_Shdr);
    const std::uint64_t aligned = AlignUp(bytes.size(), dynamic_alignment);
    std::vector<unsigned char> copied_dynamic;
    if (dynamic.p_offset % alignof(Elf32_Dyn) != 0) {
        copied_dynamic.assign(bytes.begin() + dynamic.p_offset,
                              bytes.begin() + dynamic.p_offset + dynamic.p_filesz);
    }
    const std::uint64_t dynamic_copy_offset = aligned;
    const std::uint64_t section_offset =
        copied_dynamic.empty()
            ? AlignUp(bytes.size(), section_alignment)
            : AlignUp(dynamic_copy_offset + copied_dynamic.size(), section_alignment);
    const std::uint64_t new_size = section_offset + section_count * sizeof(Elf32_Shdr);
    if (new_size > 0xFFFFFFFFull) {
        return false;
    }
    image->resize(static_cast<std::size_t>(aligned), 0);
    if (!copied_dynamic.empty()) {
        image->insert(image->end(), copied_dynamic.begin(), copied_dynamic.end());
    }
    if (section_offset > image->size()) {
        image->resize(static_cast<std::size_t>(section_offset), 0);
    }
    image->resize(static_cast<std::size_t>(new_size), 0);

    Elf32_Shdr dynamic_section{};
    dynamic_section.sh_type = SHT_DYNAMIC;
    dynamic_section.sh_flags = SHF_ALLOC | SHF_WRITE;
    dynamic_section.sh_addr = dynamic.p_vaddr;
    dynamic_section.sh_offset = static_cast<std::uint32_t>(
        copied_dynamic.empty() ? dynamic.p_offset : dynamic_copy_offset);
    dynamic_section.sh_size = dynamic.p_filesz;
    dynamic_section.sh_link = 2;
    dynamic_section.sh_addralign = 4;
    dynamic_section.sh_entsize = sizeof(Elf32_Dyn);
    WriteAt(image, section_offset + sizeof(Elf32_Shdr), dynamic_section);

    Elf32_Shdr strings_section{};
    strings_section.sh_type = SHT_STRTAB;
    strings_section.sh_flags = SHF_ALLOC;
    strings_section.sh_addr = string_address;
    strings_section.sh_offset = static_cast<std::uint32_t>(string_offset);
    strings_section.sh_size = string_size;
    strings_section.sh_addralign = 1;
    WriteAt(image, section_offset + 2 * sizeof(Elf32_Shdr), strings_section);

    if (has_symbols) {
        Elf32_Shdr symbols_section{};
        symbols_section.sh_type = SHT_DYNSYM;
        symbols_section.sh_flags = SHF_ALLOC;
        symbols_section.sh_addr = symbol_address;
        symbols_section.sh_offset = static_cast<std::uint32_t>(symbol_offset);
        symbols_section.sh_size = symbol_count * symbol_size;
        symbols_section.sh_link = 2;
        symbols_section.sh_info = first_global_symbol;
        symbols_section.sh_addralign = 4;
        symbols_section.sh_entsize = symbol_size;
        WriteAt(image, section_offset + 3 * sizeof(Elf32_Shdr), symbols_section);
    }

    header.e_shoff = static_cast<std::uint32_t>(section_offset);
    header.e_shentsize = sizeof(Elf32_Shdr);
    header.e_shnum = static_cast<std::uint16_t>(section_count);
    header.e_shstrndx = SHN_UNDEF;
    WriteAt(image, 0, header);
    return true;
}

}  // namespace armbat
