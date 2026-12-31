/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * seh64.S - nt_try for 64-bit Windows (x64): what seh.S is on 32-bit x86.
 *
 *   NTSTATUS nt_try(void (*fn)(void *), void *arg);
 *
 * calls fn(arg): 0, or the code of the exception raised below it. On x64 the
 * kernel finds handlers through the unwind tables: this function's carries
 * nt_try_handler (seh64.c), which unwinds back here with the code in rax.
 * (The C code must be built with unwind tables, the x64 default.)
 */
	.text
	.globl	nt_try
	.globl	nt_try_landing
	.def	nt_try; .scl 2; .type 32; .endef
	.seh_proc nt_try
nt_try:
	pushq	%rbp
	.seh_pushreg %rbp
	movq	%rsp, %rbp
	.seh_setframe %rbp, 0
	subq	$32, %rsp               /* the callee's home space */
	.seh_stackalloc 32
	.seh_endprologue
	.seh_handler nt_try_handler, @except
	movq	%rcx, %rax
	movq	%rdx, %rcx
	call	*%rax
	xorl	%eax, %eax
nt_try_landing:                         /* RtlUnwindEx comes here: rax = the code */
	nop
	leaq	0(%rbp), %rsp
	popq	%rbp
	ret
	.seh_endproc
