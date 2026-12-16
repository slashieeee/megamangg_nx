#ifndef MM_ELF_LOADER_H
#define MM_ELF_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void *(*ElfSymbolResolver)(const char *name);

typedef struct LoadedElf LoadedElf;

LoadedElf *elf_load_memory(const uint8_t *elf_bytes, size_t elf_size, ElfSymbolResolver resolver);
void *elf_find_symbol(const LoadedElf *elf, const char *name);
void elf_unload(LoadedElf *elf);

#endif
