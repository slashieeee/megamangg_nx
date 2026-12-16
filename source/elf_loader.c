#include "elf_loader.h"
#include "log.h"

#include <elf.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64     257
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT  1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE  1027
#endif

#define PAGE_SIZE 0x1000ULL
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1ULL))
#define ALIGN_UP(x, a)   (((x) + ((a) - 1ULL)) & ~((a) - 1ULL))

struct LoadedElf {
    bool use_proc_code;
    void *base;
    size_t total_size;
    VirtmemReservation *reservation;

    /* For svcMapProcessCodeMemory path */
    void *backing;

    /* For CodeMemory fallback path */
    void *rx_backing;
    size_t rx_size;
    Handle rx_handle;
    void *rw_backing;
    size_t rw_off;
    size_t rw_size;
    Handle rw_handle;

    /* Dynamic symbol tables inside loaded image */
    const Elf64_Sym *dynsym;
    const char *dynstr;
    size_t dynsym_count;

    /* Destructors */
    void (**fini_array)(void);
    size_t fini_count;
};

static size_t count_dynsym_from_gnu_hash(const uint32_t *gh) {
    uint32_t nbuckets = gh[0];
    uint32_t symoffset = gh[1];
    uint32_t bloom_size = gh[2];
    const uint64_t *bloom = (const uint64_t *)(gh + 4);
    const uint32_t *buckets = (const uint32_t *)(bloom + bloom_size);
    const uint32_t *chains = buckets + nbuckets;

    uint32_t max_sym = symoffset;
    for (uint32_t i = 0; i < nbuckets; ++i) {
        if (buckets[i] > max_sym) max_sym = buckets[i];
    }
    if (max_sym < symoffset) return symoffset;
    while ((chains[max_sym - symoffset] & 1u) == 0) {
        max_sym++;
    }
    return (size_t)max_sym + 1;
}

static uint32_t elf_flags_to_perm(uint32_t p_flags) {
    if (p_flags & PF_X) return Perm_Rx;
    if (p_flags & PF_W) return Perm_Rw;
    return Perm_R;
}

static bool apply_relocations_buf(uintptr_t write_base, uintptr_t reloc_base,
                                  const Elf64_Sym *dynsym, const char *dynstr,
                                  const Elf64_Rela *rela, size_t count,
                                  ElfSymbolResolver resolver, const char *label) {
    size_t unresolved = 0;

    for (size_t i = 0; i < count; ++i) {
        uint64_t offset = rela[i].r_offset;
        uint32_t type = (uint32_t)ELF64_R_TYPE(rela[i].r_info);
        uint32_t sym_idx = (uint32_t)ELF64_R_SYM(rela[i].r_info);
        int64_t addend = rela[i].r_addend;
        uint64_t *target = (uint64_t *)(write_base + offset);

        if (type == R_AARCH64_RELATIVE) {
            *target = (uint64_t)(reloc_base + (int64_t)addend);
        } else if (type == R_AARCH64_ABS64 || type == R_AARCH64_GLOB_DAT || type == R_AARCH64_JUMP_SLOT) {
            const Elf64_Sym *sym = &dynsym[sym_idx];
            const char *name = dynstr + sym->st_name;
            uint64_t sym_val = 0;

            if (sym->st_shndx != SHN_UNDEF) {
                sym_val = reloc_base + sym->st_value;
            } else {
                void *resolved = resolver ? resolver(name) : NULL;
                if (resolved) {
                    sym_val = (uint64_t)(uintptr_t)resolved;
                } else if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
                    sym_val = 0;
                    mm_log("elf: weak undefined symbol left NULL: %s", name);
                } else {
                    mm_log("elf: UNRESOLVED symbol (%s): %s", label, name);
                    unresolved++;
                    continue;
                }
            }
            *target = sym_val + (uint64_t)addend;
        } else {
            mm_log("elf: unsupported relocation type %u in %s", type, label);
            return false;
        }
    }

    if (unresolved > 0) {
        mm_log("elf: %zu unresolved symbols in %s", unresolved, label);
        return false;
    }
    return true;
}

LoadedElf *elf_load_memory(const uint8_t *elf_bytes, size_t elf_size, ElfSymbolResolver resolver) {
    if (!elf_bytes || elf_size < sizeof(Elf64_Ehdr)) return NULL;
    const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *)elf_bytes;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr->e_machine != EM_AARCH64) {
        mm_log("elf_load: invalid ELF64 AArch64 header");
        return NULL;
    }

    const Elf64_Phdr *phdrs = (const Elf64_Phdr *)(elf_bytes + ehdr->e_phoff);
    uint64_t min_vaddr = UINT64_MAX;
    uint64_t max_vaddr = 0;
    uint64_t rx_end = 0;
    uint64_t rw_start = UINT64_MAX;
    const Elf64_Phdr *dyn_phdr = NULL;

    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        const Elf64_Phdr *ph = &phdrs[i];
        if (ph->p_type == PT_LOAD) {
            uint64_t s = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
            uint64_t e = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
            if (s < min_vaddr) min_vaddr = s;
            if (e > max_vaddr) max_vaddr = e;
            if (ph->p_flags & PF_W) {
                if (s < rw_start) rw_start = s;
            } else {
                if (e > rx_end) rx_end = e;
            }
        } else if (ph->p_type == PT_DYNAMIC) {
            dyn_phdr = ph;
        }
    }

    if (min_vaddr != 0 || max_vaddr == 0 || !dyn_phdr) {
        mm_log("elf_load: unexpected segment layout (min=0x%llx max=0x%llx)",
               (unsigned long long)min_vaddr, (unsigned long long)max_vaddr);
        return NULL;
    }

    size_t total_size = (size_t)max_vaddr;
    mm_log("elf_load: total_size=0x%zx rx_end=0x%llx rw_start=0x%llx",
           total_size, (unsigned long long)rx_end, (unsigned long long)rw_start);

    LoadedElf *elf = (LoadedElf *)calloc(1, sizeof(LoadedElf));
    if (!elf) return NULL;
    elf->total_size = total_size;

    /* Reserve a single contiguous virtual range in the CodeMemory/AliasCode region */
    virtmemLock();
    elf->base = virtmemFindCodeMemory(total_size, PAGE_SIZE);
    if (elf->base) {
        elf->reservation = virtmemAddReservation(elf->base, total_size);
    }
    virtmemUnlock();

    if (!elf->base || !elf->reservation) {
        mm_log("elf_load: virtmemFindCodeMemory(0x%zx) failed", total_size);
        free(elf);
        return NULL;
    }
    uintptr_t reloc_base = (uintptr_t)elf->base;
    mm_log("elf_load: reserved VA base=%p..%p", elf->base, (uint8_t *)elf->base + total_size);

    /* Stage full image into writable heap buffer and apply ALL relocations BEFORE mapping.
     * Horizon OS only allows svcSetProcessMemoryPermission to be called ONCE per ModCode page. */
    uint8_t *staged = (uint8_t *)aligned_alloc(PAGE_SIZE, total_size);
    if (!staged) {
        mm_log("elf_load: OOM allocating staged image (0x%zx)", total_size);
        elf_unload(elf);
        return NULL;
    }
    memset(staged, 0, total_size);
    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        const Elf64_Phdr *ph = &phdrs[i];
        if (ph->p_type == PT_LOAD && ph->p_filesz > 0) {
            memcpy(staged + ph->p_vaddr, elf_bytes + ph->p_offset, ph->p_filesz);
        }
    }

    uintptr_t staged_base = (uintptr_t)staged;
    const Elf64_Dyn *dyn = (const Elf64_Dyn *)(staged_base + dyn_phdr->p_vaddr);
    uint64_t symtab_off = 0, strtab_off = 0;
    uint64_t rela_off = 0, rela_sz = 0;
    uint64_t jmprel_off = 0, jmprel_sz = 0;
    uint64_t init_off = 0, init_sz = 0;
    uint64_t fini_off = 0, fini_sz = 0;
    uint64_t gnu_hash_off = 0, sysv_hash_off = 0;

    for (; dyn->d_tag != DT_NULL; ++dyn) {
        switch (dyn->d_tag) {
            case DT_SYMTAB:      symtab_off = dyn->d_un.d_ptr; break;
            case DT_STRTAB:      strtab_off = dyn->d_un.d_ptr; break;
            case DT_RELA:        rela_off = dyn->d_un.d_ptr; break;
            case DT_RELASZ:      rela_sz = dyn->d_un.d_val; break;
            case DT_JMPREL:      jmprel_off = dyn->d_un.d_ptr; break;
            case DT_PLTRELSZ:    jmprel_sz = dyn->d_un.d_val; break;
            case DT_INIT_ARRAY:  init_off = dyn->d_un.d_ptr; break;
            case DT_INIT_ARRAYSZ:init_sz = dyn->d_un.d_val; break;
            case DT_FINI_ARRAY:  fini_off = dyn->d_un.d_ptr; break;
            case DT_FINI_ARRAYSZ:fini_sz = dyn->d_un.d_val; break;
            case DT_GNU_HASH:    gnu_hash_off = dyn->d_un.d_ptr; break;
            case DT_HASH:        sysv_hash_off = dyn->d_un.d_ptr; break;
            default: break;
        }
    }

    if (!symtab_off || !strtab_off) {
        mm_log("elf_load: missing DT_SYMTAB or DT_STRTAB");
        free(staged);
        elf_unload(elf);
        return NULL;
    }

    const Elf64_Sym *staged_dynsym = (const Elf64_Sym *)(staged_base + symtab_off);
    const char *staged_dynstr = (const char *)(staged_base + strtab_off);

    if (gnu_hash_off) {
        elf->dynsym_count = count_dynsym_from_gnu_hash((const uint32_t *)(staged_base + gnu_hash_off));
    } else if (sysv_hash_off) {
        elf->dynsym_count = ((const uint32_t *)(staged_base + sysv_hash_off))[1];
    }
    mm_log("elf_load: dynsym_count=%zu rela=%llu jmprel=%llu",
           elf->dynsym_count,
           (unsigned long long)(rela_sz / sizeof(Elf64_Rela)),
           (unsigned long long)(jmprel_sz / sizeof(Elf64_Rela)));

    if (rela_off && rela_sz > 0) {
        if (!apply_relocations_buf(staged_base, reloc_base, staged_dynsym, staged_dynstr,
                                   (const Elf64_Rela *)(staged_base + rela_off),
                                   (size_t)(rela_sz / sizeof(Elf64_Rela)),
                                   resolver, ".rela.dyn")) {
            free(staged);
            elf_unload(elf);
            return NULL;
        }
    }
    if (jmprel_off && jmprel_sz > 0) {
        if (!apply_relocations_buf(staged_base, reloc_base, staged_dynsym, staged_dynstr,
                                   (const Elf64_Rela *)(staged_base + jmprel_off),
                                   (size_t)(jmprel_sz / sizeof(Elf64_Rela)),
                                   resolver, ".rela.plt")) {
            free(staged);
            elf_unload(elf);
            return NULL;
        }
    }
    mm_log("elf_load: all relocations applied in staging buffer");

    Handle own_proc = envGetOwnProcessHandle();
    bool mapped = false;

    /* Path 1: svcMapProcessCodeMemory + single-pass svcSetProcessMemoryPermission per segment */
    if (own_proc != INVALID_HANDLE) {
        armDCacheFlush(staged, total_size);
        Result rc = svcMapProcessCodeMemory(own_proc, (u64)elf->base, (u64)staged, total_size);
        if (R_SUCCEEDED(rc)) {
            elf->backing = staged;
            elf->use_proc_code = true;
            bool perms_ok = true;
            for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
                const Elf64_Phdr *ph = &phdrs[i];
                if (ph->p_type != PT_LOAD) continue;
                uint64_t s = ALIGN_DOWN(ph->p_vaddr, PAGE_SIZE);
                uint64_t e = ALIGN_UP(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
                uint32_t perm = elf_flags_to_perm(ph->p_flags);
                rc = svcSetProcessMemoryPermission(own_proc, (u64)(reloc_base + s), (u64)(e - s), perm);
                if (R_FAILED(rc)) {
                    mm_log("elf_load: svcSetProcessMemoryPermission(off=0x%llx sz=0x%llx perm=0x%x) failed: 0x%x",
                           (unsigned long long)s, (unsigned long long)(e - s), perm, rc);
                    perms_ok = false;
                    break;
                }
                if (perm == Perm_Rx) {
                    armICacheInvalidate((void *)(reloc_base + s), (size_t)(e - s));
                }
                mm_log("elf_load: seg[%u] off=0x%llx sz=0x%llx perm=0x%x ok",
                       i, (unsigned long long)s, (unsigned long long)(e - s), perm);
            }
            if (perms_ok) {
                mapped = true;
                mm_log("elf_load: mapped cleanly via svcMapProcessCodeMemory");
            } else {
                svcUnmapProcessCodeMemory(own_proc, (u64)elf->base, (u64)elf->backing, total_size);
                elf->backing = NULL;
                elf->use_proc_code = false;
            }
        } else {
            mm_log("elf_load: svcMapProcessCodeMemory failed: 0x%x (trying CodeMemory fallback)", rc);
        }
    }

    /* Path 2: Dual CodeMemory fallback (RX prefix via MapSlave + RW suffix via MapOwner) */
    if (!mapped) {
        if (rx_end > rw_start || rw_start >= total_size) {
            mm_log("elf_load: overlapping RX/RW segments cannot use CodeMemory fallback");
            free(staged);
            elf_unload(elf);
            return NULL;
        }
        elf->rx_size = (size_t)rx_end;
        elf->rw_off = (size_t)rw_start;
        elf->rw_size = total_size - elf->rw_off;

        elf->rx_backing = aligned_alloc(PAGE_SIZE, elf->rx_size);
        elf->rw_backing = aligned_alloc(PAGE_SIZE, elf->rw_size);
        if (!elf->rx_backing || !elf->rw_backing) {
            mm_log("elf_load: OOM allocating CodeMemory backings");
            free(staged);
            elf_unload(elf);
            return NULL;
        }
        memcpy(elf->rx_backing, staged, elf->rx_size);
        memcpy(elf->rw_backing, staged + elf->rw_off, elf->rw_size);
        free(staged);
        staged = NULL;

        armDCacheFlush(elf->rx_backing, elf->rx_size);
        armDCacheFlush(elf->rw_backing, elf->rw_size);

        Result rc1 = svcCreateCodeMemory(&elf->rx_handle, elf->rx_backing, elf->rx_size);
        Result rc2 = R_SUCCEEDED(rc1)
            ? svcControlCodeMemory(elf->rx_handle, CodeMapOperation_MapSlave,
                                   elf->base, elf->rx_size, Perm_Rx)
            : rc1;
        Result rc3 = R_SUCCEEDED(rc2)
            ? svcCreateCodeMemory(&elf->rw_handle, elf->rw_backing, elf->rw_size)
            : rc2;
        Result rc4 = R_SUCCEEDED(rc3)
            ? svcControlCodeMemory(elf->rw_handle, CodeMapOperation_MapOwner,
                                   (uint8_t *)elf->base + elf->rw_off, elf->rw_size, Perm_Rw)
            : rc3;

        if (R_FAILED(rc4)) {
            mm_log("elf_load: CodeMemory fallback failed (rc1=0x%x rc2=0x%x rc3=0x%x rc4=0x%x)",
                   rc1, rc2, rc3, rc4);
            elf_unload(elf);
            return NULL;
        }
        armICacheInvalidate(elf->base, elf->rx_size);
        mapped = true;
        mm_log("elf_load: mapped via CodeMemory (RX 0x%zx + RW @0x%zx 0x%zx)",
               elf->rx_size, elf->rw_off, elf->rw_size);
    }

    elf->dynsym = (const Elf64_Sym *)(reloc_base + symtab_off);
    elf->dynstr = (const char *)(reloc_base + strtab_off);
    if (fini_off && fini_sz > 0) {
        elf->fini_array = (void (**)(void))(reloc_base + fini_off);
        elf->fini_count = (size_t)(fini_sz / sizeof(void *));
    }

    /* Run DT_INIT_ARRAY constructors */
    if (init_off && init_sz > 0) {
        void (**init_array)(void) = (void (**)(void))(reloc_base + init_off);
        size_t init_count = (size_t)(init_sz / sizeof(void *));
        mm_log("elf_load: running %zu init_array constructors", init_count);
        for (size_t i = 0; i < init_count; ++i) {
            if (init_array[i]) {
                mm_log("elf_load: calling init_array[%zu] = %p", i, (void *)init_array[i]);
                init_array[i]();
            }
        }
        mm_log("elf_load: constructors complete!");
    }

    return elf;
}

void *elf_find_symbol(const LoadedElf *elf, const char *name) {
    if (!elf || !name || !elf->dynsym || !elf->dynstr) return NULL;
    for (size_t i = 0; i < elf->dynsym_count; ++i) {
        const Elf64_Sym *s = &elf->dynsym[i];
        if (s->st_shndx != SHN_UNDEF && strcmp(elf->dynstr + s->st_name, name) == 0) {
            return (void *)((uintptr_t)elf->base + s->st_value);
        }
    }
    return NULL;
}

void elf_unload(LoadedElf *elf) {
    if (!elf) return;
    if (elf->fini_array) {
        for (size_t i = elf->fini_count; i > 0; --i) {
            if (elf->fini_array[i - 1]) elf->fini_array[i - 1]();
        }
    }
    if (elf->use_proc_code) {
        Handle own_proc = envGetOwnProcessHandle();
        if (own_proc != INVALID_HANDLE && elf->base && elf->backing) {
            svcUnmapProcessCodeMemory(own_proc, (u64)elf->base, (u64)elf->backing, elf->total_size);
        }
        free(elf->backing);
    } else {
        if (elf->rw_handle) {
            svcControlCodeMemory(elf->rw_handle, CodeMapOperation_UnmapOwner,
                                 (uint8_t *)elf->base + elf->rw_off, elf->rw_size, 0);
            svcCloseHandle(elf->rw_handle);
        }
        if (elf->rx_handle) {
            svcControlCodeMemory(elf->rx_handle, CodeMapOperation_UnmapSlave,
                                 elf->base, elf->rx_size, 0);
            svcCloseHandle(elf->rx_handle);
        }
        free(elf->rw_backing);
        free(elf->rx_backing);
    }
    if (elf->reservation) {
        virtmemLock();
        virtmemRemoveReservation(elf->reservation);
        virtmemUnlock();
    }
    free(elf);
}
