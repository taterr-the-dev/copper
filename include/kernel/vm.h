#ifndef _KERNEL_VM_H
#define _KERNEL_VM_H
#include <kernel/types.h>
#include <kernel/spinlock.h>
#define MMAP_BASE 0x40000000ULL
extern uint64_t boot_cr3;
extern spinlock_t vm_lock;
void vm_init(void);
uint64_t *vm_new_as(void);
void vm_map(uint64_t *pml4, uint64_t va, uint64_t pa, uint64_t flags);
int vm_map_chk(uint64_t *pml4, uint64_t va, uint64_t pa, uint64_t flags);
void vm_free_as(uint64_t *pml4);
int vm_map_if_absent(uint64_t *pml4, uint64_t va, uint64_t pa, uint64_t flags);
uint64_t *vm_clone_as(uint64_t *src);
int vm_cow_handle(uint64_t *cr3, uint64_t va);
void vm_map_kernel_shared(uint64_t va, uint64_t pa, uint64_t flags);
int vm_user_range_ok(uint64_t cr3, uint64_t addr, uint64_t size);
int vm_user_fixup_write(uint64_t cr3, uint64_t va);
int vm_unmap_page(uint64_t cr3, uint64_t va);
int vm_protect_page(uint64_t cr3, uint64_t va, int prot);
#endif
void vm_sanitize_boot_cr3(void);
