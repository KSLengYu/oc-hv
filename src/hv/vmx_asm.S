/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

/* OC-HV x86_64 VMX assembly wrappers (Microsoft x64 ABI, COFF no underscore). */
.text

.globl asm_vmxon
asm_vmxon:
    xorl %eax, %eax
    vmxon (%rcx)
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_vmxoff
asm_vmxoff:
    xorl %eax, %eax
    vmxoff
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_vmclear
asm_vmclear:
    xorl %eax, %eax
    vmclear (%rcx)
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_vmptrld
asm_vmptrld:
    xorl %eax, %eax
    vmptrld (%rcx)
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_vmread
asm_vmread:
    xorl %eax, %eax
    vmread %rcx, %r8
    jc 1f
    jz 2f
    movq %r8, (%rdx)
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_vmwrite
asm_vmwrite:
    xorl %eax, %eax
    vmwrite %rdx, %rcx
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_invept
asm_invept:
    xorl %eax, %eax
    invept (%rdx), %rcx
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

.globl asm_invvpid
asm_invvpid:
    xorl %eax, %eax
    invvpid (%rdx), %rcx
    jc 1f
    jz 2f
    ret
1:  movl $1, %eax
    ret
2:  movl $2, %eax
    ret

/* int asm_vmx_launch_cpu(HV_VCPU *vcpu) */
.globl asm_vmx_launch_cpu
asm_vmx_launch_cpu:
    pushfq
    pushq %rbx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    movq %rcx, %rbx                  /* save vcpu */
    subq $32, %rsp                   /* MS x64 shadow space (rsp is 16B aligned) */
    leaq 32(%rsp), %rdx              /* guest_rsp */
    leaq .Lguest_resume(%rip), %r8   /* guest_rip */
    call hv_prepare_vmcs
    addq $32, %rsp

    testl %eax, %eax
    jnz .Llaunch_exit

    vmlaunch
    jc .Llaunch_cf
    jz .Llaunch_zf
    movl $3, %eax
    jmp .Llaunch_exit

.Llaunch_cf:
    movl $1, %eax
    jmp .Llaunch_exit

.Llaunch_zf:
    movl $2, %eax
    jmp .Llaunch_exit

.Lguest_resume:
    xorl %eax, %eax

.Llaunch_exit:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rbx
    popfq
    ret

/* Host VM-Exit entry point.
 * HOST_RSP = stack_top - 48 (16B aligned).
 * [HOST_RSP + 0..39]  = reserved 5-qword iretq frame for devirt.
 * [HOST_RSP + 40]     = HV_VCPU* pointer.
 */
.globl asm_vmx_vmexit_entry
asm_vmx_vmexit_entry:
    pushq %r15
    pushq %r14
    pushq %r13
    pushq %r12
    pushq %r11
    pushq %r10
    pushq %r9
    pushq %r8
    pushq %rdi
    pushq %rsi
    pushq %rbp
    pushq %rbx
    pushq %rdx
    pushq %rcx
    pushq %rax

    /* 15 pushes = 120 bytes; [rsp + 160] holds HV_VCPU* */
    movq 160(%rsp), %rcx             /* arg1: vcpu */
    movq %rsp, %rdx                  /* arg2: GUEST_REGS* */
    subq $40, %rsp                   /* 32B shadow + 8B align to 16B */
    call hv_vmexit_handler
    addq $40, %rsp

    cmpl $1, %eax
    je .Ldo_devirt
    cmpl $2, %eax
    je .Ldo_launch_l2

.Ldo_vmresume:
    popq %rax
    popq %rcx
    popq %rdx
    popq %rbx
    popq %rbp
    popq %rsi
    popq %rdi
    popq %r8
    popq %r9
    popq %r10
    popq %r11
    popq %r12
    popq %r13
    popq %r14
    popq %r15
    vmresume

    /* VMRESUME failure fallback: if in L2, reflect error to L1; else halt. */
    pushq %r15
    pushq %r14
    pushq %r13
    pushq %r12
    pushq %r11
    pushq %r10
    pushq %r9
    pushq %r8
    pushq %rdi
    pushq %rsi
    pushq %rbp
    pushq %rbx
    pushq %rdx
    pushq %rcx
    pushq %rax
    movq 160(%rsp), %rcx             /* vcpu at original [HOST_RSP + 40] */
    movq %rsp, %rdx                  /* regs */
    subq $40, %rsp
    call hv_vmresume_fail_check
    addq $40, %rsp
    testl %eax, %eax
    jnz .Ldo_vmresume
1:  cli
    hlt
    jmp 1b

.Ldo_launch_l2:
    popq %rax
    popq %rcx
    popq %rdx
    popq %rbx
    popq %rbp
    popq %rsi
    popq %rdi
    popq %r8
    popq %r9
    popq %r10
    popq %r11
    popq %r12
    popq %r13
    popq %r14
    popq %r15
    vmlaunch

    /* VMLAUNCH into VMCS02 failed; push Guest regs back and reflect error to L1. */
    pushq %r15
    pushq %r14
    pushq %r13
    pushq %r12
    pushq %r11
    pushq %r10
    pushq %r9
    pushq %r8
    pushq %rdi
    pushq %rsi
    pushq %rbp
    pushq %rbx
    pushq %rdx
    pushq %rcx
    pushq %rax
    movq 160(%rsp), %rcx
    movq %rsp, %rdx
    subq $40, %rsp
    call hv_nested_vmlaunch_fail
    addq $40, %rsp
    jmp .Ldo_vmresume

.Ldo_devirt:
    cli
    movq 160(%rsp), %rcx
    subq $40, %rsp
    call hv_get_devirt_state         /* returns DEVIRT_STATE* in %rax */
    addq $40, %rsp
    movq %rax, %rsi                  /* rsi = DEVIRT_STATE* */

    /* Build 5-qword iretq frame at [rsp + 120..159] (exact [HOST_RSP + 0..39]) */
    movq 0x00(%rsi), %rbx            /* guest_rip */
    movq %rbx, 120(%rsp)
    movzwq 0x4C(%rsi), %rbx          /* guest_cs */
    movq %rbx, 128(%rsp)
    movq 0x10(%rsi), %rbx            /* guest_rflags */
    movq %rbx, 136(%rsp)
    movq 0x08(%rsi), %rbx            /* guest_rsp */
    movq %rbx, 144(%rsp)
    movzwq 0x4E(%rsi), %rbx          /* guest_ss */
    movq %rbx, 152(%rsp)

    /* Restore Guest GDTR / IDTR first so segment reloads reference Guest GDT */
    lgdt 0x38(%rsi)
    lidt 0x42(%rsi)

    /* Restore Guest data segment selectors BEFORE restoring FS_BASE / GS_BASE */
    movw 0x50(%rsi), %ax
    movw %ax, %ds
    movw 0x52(%rsi), %ax
    movw %ax, %es
    movw 0x54(%rsi), %ax
    movw %ax, %fs
    movw 0x56(%rsi), %ax
    movw %ax, %gs

    /* Restore Guest FS_BASE / GS_BASE MSRs */
    movl $0xC0000100, %ecx
    movq 0x28(%rsi), %rax
    movq %rax, %rdx
    shrq $32, %rdx
    wrmsr

    movl $0xC0000101, %ecx
    movq 0x30(%rsi), %rax
    movq %rax, %rdx
    shrq $32, %rdx
    wrmsr

    /* Restore Guest CR3 */
    movq 0x18(%rsi), %rbx
    movq %rbx, %cr3

    /* Save Guest CR4 in %r8 across VMXOFF, exit VMX operation, restore CR4 */
    movq 0x20(%rsi), %r8
    vmxoff
    movq %r8, %cr4

    /* Restore all 15 Guest GPRs and atomically return with RIP/CS/RFLAGS/RSP/SS */
    popq %rax
    popq %rcx
    popq %rdx
    popq %rbx
    popq %rbp
    popq %rsi
    popq %rdi
    popq %r8
    popq %r9
    popq %r10
    popq %r11
    popq %r12
    popq %r13
    popq %r14
    popq %r15
    iretq

/* Minimal Host exception catcher: latch fault state and halt/reset in Ring -1. */
.globl asm_host_exc_stub
asm_host_exc_stub:
    cli
    movq %gs:8, %rcx
    andq $-16, %rsp
    subq $32, %rsp
    call hv_host_exception_fault
1:  cli
    hlt
    jmp 1b

/* NMI in VMX root mode: record pending NMI in vcpu->host_nmi_pending (%gs:0) and return. */
.globl asm_host_nmi_stub
asm_host_nmi_stub:
    movb $1, %gs:0
    iretq

/* void asm_vmcall(uint64_t magic, uint64_t cmd, uint64_t arg1, uint64_t arg2, uint64_t out4[4]) */
.globl asm_vmcall
asm_vmcall:
    pushq %rbx
    movq 48(%rsp), %r10              /* 5th arg: out4 (32B shadow + 8B ret + 8B push rbx = 48) */
    movq %rcx, %rax                  /* magic */
    movq %rdx, %rcx                  /* cmd */
    movq %r8,  %rdx                  /* arg1 */
    movq %r9,  %rbx                  /* arg2 */
    vmcall
    testq %r10, %r10
    jz 1f
    movq %rax, 0(%r10)
    movq %rbx, 8(%r10)
    movq %rcx, 16(%r10)
    movq %rdx, 24(%r10)
1:  popq %rbx
    ret

/* Tiny L2 guest code executed during OcHvTest Nested VT-x self-test. */
.globl asm_l2_test_guest
asm_l2_test_guest:
    movabsq $0x12345678ABCDEF01, %rax
    vmcall
1:  jmp 1b

/* int asm_l1_nested_run(uint64_t vmcs12_pa, uint64_t *out_rax, uint64_t *out_exit_reason)
 * Runs L1 VMLAUNCH into L2, catching the reflected VM-Exit at .Ll1_vmexit_target.
 */
.globl asm_l1_nested_run
asm_l1_nested_run:
    pushfq
    pushq %rbx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    /* Save out_rax (%rdx) and out_exit_reason (%r8) right on L1 stack */
    pushq %r8
    pushq %rdx

    /* Set VMCS12 HOST_RSP = %rsp, HOST_RIP = .Ll1_vmexit_target */
    movq $0x6C14, %rcx               /* VMCS_HOST_RSP */
    vmwrite %rsp, %rcx
    movq $0x6C16, %rcx               /* VMCS_HOST_RIP */
    leaq .Ll1_vmexit_target(%rip), %rax
    vmwrite %rax, %rcx

    vmlaunch
    jc .Ll1_launch_cf
    jz .Ll1_launch_zf
    movl $3, %eax
    jmp .Ll1_done

.Ll1_launch_cf:
    movl $1, %eax
    jmp .Ll1_done

.Ll1_launch_zf:
    movl $2, %eax
    jmp .Ll1_done

.Ll1_vmexit_target:
    movq %rax, %r10                  /* L2 RAX preserved across L2->L1 exit */
    movq $0x4402, %rcx               /* VMCS_VM_EXIT_REASON */
    vmread %rcx, %r11
    movq 0(%rsp), %rdi               /* out_rax */
    testq %rdi, %rdi
    jz 1f
    movq %r10, (%rdi)
1:  movq 8(%rsp), %rdi               /* out_exit_reason */
    testq %rdi, %rdi
    jz 2f
    movq %r11, (%rdi)
2:  xorl %eax, %eax

.Ll1_done:
    addq $16, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rbx
    popfq
    ret
