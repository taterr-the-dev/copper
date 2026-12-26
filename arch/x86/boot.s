.section .multiboot, "a"
.align 8
mboot1_start:
    .long 0x1BADB002
    .long 0x00010007
    .long 0xE4514FF7
    .long mboot1_start
    .long 0x10000000
    .long _load_end
    .long _kernel_end
    .long _start
    .long 0
    .long 1024
    .long 768
    .long 32
.section .text
.code32
.global _start
.extern kernel_main
_start:
    cli
    mov $stack_top, %esp
    mov %eax, %edi
    mov %ebx, %esi
    cmp $0x2BADB002, %eax
    jne .halt
    pushf
    pop %eax
    mov %eax, %ecx
    xor $0x200000, %eax
    push %eax
    popf
    pushf
    pop %eax
    push %ecx
    popf
    cmp %ecx, %eax
    je .halt
    mov $0x80000000, %eax
    cpuid
    cmp $0x80000001, %eax
    jb .halt
    mov $0x80000001, %eax
    cpuid
    test $0x20000000, %edx
    jz .halt
    mov $pml4, %eax
    mov %eax, %cr3
    mov $pdpt_low, %eax
    or $0x03, %eax
    mov %eax, pml4
    mov $pd_low, %eax
    or $0x03, %eax
    mov %eax, pdpt_low
    mov $_kernel_end, %ecx
    sub $0x10000000, %ecx
    add $0x1FFFFF, %ecx
    shr $21, %ecx
    mov $pd_low, %ebp
    add $1024, %ebp
    mov $0x10000083, %eax
    test %ecx, %ecx
    jz 3f
2:
    mov %eax, (%ebp)
    add $0x200000, %eax
    add $8, %ebp
    dec %ecx
    jnz 2b
3:
    mov $pdpt_phys, %eax
    or $0x03, %eax
    mov %eax, pml4 + 2048
    mov $pd_phys, %eax
    or $0x03, %eax
    mov %eax, pdpt_phys
    mov $pd_phys, %ebp
    mov $0x83, %eax
    xor %ecx, %ecx
1:
    mov %eax, (%ebp)
    add $0x200000, %eax
    add $8, %ebp
    inc %ecx
    cmp $512, %ecx
    jb 1b
    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4
    mov $0xC0000080, %ecx
    rdmsr
    or $0x100, %eax
    wrmsr
    mov %cr0, %eax
    or $0x80000000, %eax
    mov %eax, %cr0
    lgdt gdt64_pointer
    ljmp $0x08, $long_mode_start
.halt:
    hlt
    jmp .halt
.code64
long_mode_start:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss
    mov %edi, %edi
    mov %esi, %esi
    call kernel_main
.halt64:
    cli
    hlt
    jmp .halt64
.section .data
.align 4096
pml4:      .space 4096, 0
pdpt_low:  .space 4096, 0
pd_low:    .space 4096, 0
pdpt_phys: .space 4096, 0
pd_phys:   .space 4096, 0
.section .bss
.align 16
stack_bottom:
    .space 16384
.global stack_top
stack_top:
.section .rodata
gdt64:
    .quad 0
gdt64_code:
    .quad 0x00AF9A000000FFFF
gdt64_data:
    .quad 0x00CF92000000FFFF
gdt64_pointer:
    .short gdt64_pointer - gdt64 - 1
    .quad gdt64
