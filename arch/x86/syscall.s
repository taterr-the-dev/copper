.code64
.extern syscall_dispatch
.set PERCPU_KERNEL_STACK, 16
.set PERCPU_SYSCALL_SCRATCH, 24
.section .bss
.align 16
.global force_iret
force_iret: .byte 0
.section .text
.global syscall_entry
syscall_entry:
    cli
    mov %rsp, %gs:PERCPU_SYSCALL_SCRATCH
    mov %gs:PERCPU_KERNEL_STACK, %rsp
    pushq %gs:PERCPU_SYSCALL_SCRATCH
    push %rcx
    push %r11
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rbp
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rbx
    push %rax
    mov %rsp, %rdi
    sti
    call syscall_dispatch
    cli
    mov %rax, debug_syscall_ret(%rip)
    mov %rax, (%rsp)
    call sched_preempt_check
    jmp .Liret_path
.Liret_path:
    movb $0, force_iret(%rip)
    pushq $0x23
    pushq 144(%rsp)
    pushq 136(%rsp)
    pushq $0x2b
    pushq 160(%rsp)
    mov 40(%rsp), %rax
    mov 48(%rsp), %rbx
    mov 56(%rsp), %rcx
    mov 64(%rsp), %rdx
    mov 72(%rsp), %rsi
    mov 80(%rsp), %rdi
    mov 88(%rsp), %rbp
    mov 96(%rsp), %r8
    mov 104(%rsp), %r9
    mov 112(%rsp), %r10
    mov 120(%rsp), %r11
    mov 128(%rsp), %r12
    mov 136(%rsp), %r13
    mov 144(%rsp), %r14
    mov 152(%rsp), %r15
    iretq
