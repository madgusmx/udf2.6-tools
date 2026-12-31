// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * seh64.c - the exception handler of nt_try (seh64.S), 64-bit Windows only.
 *
 * An exception raised below nt_try: unwind every frame down to nt_try's and
 * resume at nt_try_landing with the exception's code as nt_try's result (for
 * a page that could not be read, the status of that read).
 */
#ifdef _WIN64
typedef unsigned long SYSTEM_POWER_STATE_CONTEXT;       /* as in udf26nt.h */
#include <ntifs.h>

#ifndef EXCEPTION_UNWINDING
#define EXCEPTION_UNWINDING 2
#define EXCEPTION_EXIT_UNWIND 4
#endif

extern void nt_try_landing(void);
NTSYSAPI VOID NTAPI RtlUnwindEx(PVOID frame, PVOID ip, PEXCEPTION_RECORD r, PVOID value, PCONTEXT c, PVOID history);

EXCEPTION_DISPOSITION nt_try_handler(PEXCEPTION_RECORD r, PVOID frame, PCONTEXT c, PVOID dispatcher);

EXCEPTION_DISPOSITION nt_try_handler(PEXCEPTION_RECORD r, PVOID frame, PCONTEXT c, PVOID dispatcher)
{
	NTSTATUS code = r->ExceptionCode;

	(void)dispatcher;
	if (r->ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND))
		return ExceptionContinueSearch;         /* being unwound: not ours to answer */
	if (code == STATUS_IN_PAGE_ERROR && r->NumberParameters >= 3)
		code = (NTSTATUS)r->ExceptionInformation[2];
	RtlUnwindEx(frame, (PVOID)nt_try_landing, r, (PVOID)(LONG_PTR)code, c, NULL);
	return ExceptionContinueSearch;                 /* (not reached) */
}
#endif
