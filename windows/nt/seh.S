/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * seh.S - structured exceptions without a compiler that knows them (GCC, on
 * 32-bit x86). The cache manager, the memory manager and FsRtl report errors
 * by raising; a file system must catch them.
 *
 *   NTSTATUS __cdecl nt_try(void (__cdecl *fn)(void *), void *arg);
 *
 * calls fn(arg): 0, or the code of the exception raised below it (for a page
 * that could not be read, the status of that read). fn's frame is abandoned:
 * it must hold nothing that needs releasing.
 */
	.text
	.globl	_nt_try
_nt_try:
	pushl	%ebp
	movl	%esp, %ebp
	pushl	%ebx
	pushl	%esi
	pushl	%edi
	pushl	$handler
	pushl	%fs:0
	movl	%esp, %fs:0
	pushl	12(%ebp)
	call	*8(%ebp)
	addl	$4, %esp
	xorl	%eax, %eax
1:	popl	%fs:0                   /* esp: our registration */
	addl	$4, %esp
	popl	%edi
	popl	%esi
	popl	%ebx
	popl	%ebp
	ret

/* (record, registration, context, dispatcher): cdecl */
handler:
	movl	4(%esp), %eax
	testl	$6, 4(%eax)             /* being unwound: not ours to answer */
	jnz	3f
	cld
	movl	8(%esp), %ebx
	movl	(%eax), %ecx
	cmpl	$0xC0000006, %ecx       /* STATUS_IN_PAGE_ERROR: the read's own status */
	jne	2f
	cmpl	$3, 16(%eax)
	jb	2f
	movl	28(%eax), %ecx
2:	pushl	%ecx
	pushl	%ebx
	pushl	$0                      /* RtlUnwind(registration, here, record, 0) */
	pushl	%eax
	pushl	$4f
	pushl	%ebx
	call	_RtlUnwind@16
4:	popl	%ebx
	popl	%eax
	movl	%ebx, %esp
	jmp	1b
3:	movl	$1, %eax                /* ExceptionContinueSearch */
	ret
