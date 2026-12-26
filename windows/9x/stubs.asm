; SPDX-License-Identifier: GPL-2.0-or-later
;
; stubs.asm - the device descriptor block, the way in from the system, and
; the services of the system as C functions.
;
; Must be the first object given to the linker: the descriptor block has to
; be at the very beginning of the code segment.
;
.386p
.model flat

VXD_VMM         equ 0001h
VXD_IOS         equ 0010h
VXD_VWIN32      equ 002Ah
VXD_IFSMGR      equ 0040h

; A service with C conventions: a jump, so the caller's arguments are in place.
csvc macro name, dev, num
        public _&name
_&name:
        int     20h
        dw      8000h + num
        dw      dev
endm

; Call a service, whatever its conventions.
rsvc macro dev, num
        int     20h
        dw      num
        dw      dev
endm

_TEXT segment dword public use32 'CODE'
        assume  cs:_TEXT, ds:_TEXT

extrn   _control_c:near

        public  _VXD_DDB
_VXD_DDB label dword
        dd      0                       ; next
        dw      0400h                   ; made for Windows 95 and later
        dw      0                       ; no device number
        db      1, 0                    ; version
        dw      0                       ; flags
        db      'UDF26   '
        dd      0A0010100h              ; FSD_Init_Order: right after IFSMgr
        dd      offset _control
        dd      0, 0, 0, 0, 0           ; V86 and PM entry points, reference data
        dd      0, 0                    ; services
        dd      0
        dd      'Prev'
        dd      50h
        dd      'Rsv1', 'Rsv2', 'Rsv3'

; System messages: EAX the message. Carry: failure (and the driver goes, at Device_Init).
_control:
        cmp     eax, 23h                ; W32_DEVICEIOCONTROL: a result, not a carry
        je      short ioctl
        pushad
        cld
        push    edx
        push    ebx
        push    eax
        call    _control_c
        add     esp, 12
        cmp     eax, 1                  ; 0: carry
        popad
        ret
ioctl:
        push    ebx
        push    esi
        push    edi
        push    ebp
        cld
        push    esi                     ; its parameters
        push    0
        push    eax
        call    _control_c
        add     esp, 12
        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        clc
        ret

; ---- VMM ----
csvc    _HeapAllocate,          VXD_VMM, 04Fh
csvc    _HeapFree,              VXD_VMM, 051h
csvc    _PageAllocate,          VXD_VMM, 053h
csvc    _PageFree,              VXD_VMM, 055h
csvc    _GetFreePageCount,      VXD_VMM, 05Ah
csvc    _LinPageLock,           VXD_VMM, 063h
csvc    _LinPageUnLock,         VXD_VMM, 064h
csvc    _CreateMutex,           VXD_VMM, 101h
csvc    _DestroyMutex,          VXD_VMM, 102h
csvc    _EnterMutex,            VXD_VMM, 12Eh
csvc    _LeaveMutex,            VXD_VMM, 12Fh
csvc    _RegOpenKey,           VXD_VMM, 148h
csvc    _RegCloseKey,          VXD_VMM, 149h
csvc    _RegQueryValueEx,      VXD_VMM, 151h
csvc    _BlockOnID,             VXD_VMM, 0FAh
csvc    _SignalID,              VXD_VMM, 127h

        public _ms_now                  ; u32 ms_now(void)
_ms_now:
        rsvc    VXD_VMM, 03Fh           ; Get_System_Time
        ret

        public _get_ddb                 ; void *get_ddb(const char name[8]): the loaded driver of that name
_get_ddb:
        push    edi
        mov     edi, [esp+8]
        xor     eax, eax                ; no device number
        rsvc    VXD_VMM, 0146h          ; Get_DDB: ECX
        mov     eax, ecx
        pop     edi
        ret

        public _vm_version              ; u32 vm_version(void): 400h, 40Ah, 45Ah
_vm_version:
        rsvc    VXD_VMM, 0              ; Get_VMM_Version
        movzx   eax, ax
        ret

; void *client_ds_dx(client registers *)
        public _client_ds_dx
_client_ds_dx:
        push    ebx
        push    esi
        push    edi
        push    ebp
        mov     ebp, [esp + 20]
        rsvc    VXD_VMM, 1              ; Get_Cur_VM_Handle: EBX
        mov     eax, 3C14h              ; Client_DS, Client_DX
        rsvc    VXD_VMM, 1Ch            ; Map_Flat
        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret

; ---- IFSMgr ----
        public _ifs_version             ; u32 ifs_version(void): 0, there is none
_ifs_version:
        stc
        rsvc    VXD_IFSMGR, 0
        jnc     short @F
        xor     eax, eax
@@:     cld
        ret

csvc    IFSMgr_RegisterMount,   VXD_IFSMGR, 1
csvc    IFSMgr_Get_NetTime,     VXD_IFSMGR, 6
csvc    IFSMgr_SchedEvent,      VXD_IFSMGR, 21
csvc    IFSMgr_DosToWin32Time,  VXD_IFSMGR, 57
csvc    IFSMgr_Win32ToDosTime,  VXD_IFSMGR, 58
csvc    IFSMgr_NetToWin32Time,  VXD_IFSMGR, 59
csvc    IFSMgr_MetaMatch,       VXD_IFSMGR, 61
csvc    UniToBCS,               VXD_IFSMGR, 64
csvc    UniToUpper,             VXD_IFSMGR, 67
csvc    FcbToShort,             VXD_IFSMGR, 72
csvc    ShortToFcb,             VXD_IFSMGR, 73
csvc    IFSMgr_CheckAccessConflict, VXD_IFSMGR, 82
csvc    IFSMgr_LockFile,        VXD_IFSMGR, 83
csvc    IFSMgr_UnlockFile,      VXD_IFSMGR, 84
csvc    IFSMgr_RemoveLocks,     VXD_IFSMGR, 85
csvc    IFSMgr_CheckLocks,      VXD_IFSMGR, 86
csvc    IFSMgr_ReassignLockFileInst, VXD_IFSMGR, 88
csvc    IFSMgr_UnassignLockList, VXD_IFSMGR, 89

; ---- IOS ----
        public _ios_version
_ios_version:
        push    ebx
        stc
        rsvc    VXD_IOS, 0
        jnc     short @F
        xor     eax, eax
@@:     cld
        pop     ebx
        ret

csvc    IOS_Register,           VXD_IOS, 7

; void ios_send_scsi(IOR *, block device part of the DCB)
        public _ios_send_scsi
_ios_send_scsi:
        push    ebx
        push    esi
        push    edi
        push    ebp
        mov     esi, [esp + 20]
        mov     edi, [esp + 24]
        mov     ebx, edi
        rsvc    VXD_IOS, 4              ; IOS_SendCommand
        cld
        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret

; u32 irq_on(void): turns interrupts on; returns what EFLAGS was (bit 9: they were on)
        public _irq_on
_irq_on:
        pushfd
        pop     eax
        sti
        ret

; void ios_send(IOR *, device handle)
        public _ios_send
_ios_send:
        push    ebx
        push    esi
        push    edi
        push    ebp
        mov     esi, [esp + 20]
        mov     edi, [esp + 24]
        rsvc    VXD_IOS, 4              ; IOS_SendCommand
        cld
        pop     ebp
        pop     edi
        pop     esi
        pop     ebx
        ret

; What IOS tells its drivers: nothing concerns a file system. void aer(AEP *)
        public _aer
_aer:
        mov     eax, [esp + 4]
        mov     word ptr [eax + 2], 0   ; AEP_result: fine
        ret

; ---- arithmetic ----
        public _div_step                ; u32 div_step(u64 *a, u32 b)
_div_step:
        push    ebx
        push    esi
        mov     esi, [esp + 12]
        mov     ebx, [esp + 16]
        xor     edx, edx
        mov     eax, [esi + 4]
        div     ebx
        mov     [esi + 4], eax
        mov     eax, [esi]
        div     ebx
        mov     [esi], eax
        mov     eax, edx
        pop     esi
        pop     ebx
        ret

; What the compiler calls for 64-bit operations: EDX:EAX by ECX:EBX (or CL's equivalent in BL).
        public __U8M, __I8M, __U8LS, __I8LS, __U8RS, __I8RS
__U8M:
__I8M:
        push    ecx
        push    esi
        push    edi
        mov     esi, edx
        mov     edi, eax
        imul    esi, ebx                ; high a * low b
        imul    ecx, eax                ; high b * low a
        add     ecx, esi
        mul     ebx
        add     edx, ecx
        pop     edi
        pop     esi
        pop     ecx
        ret
__U8LS:
__I8LS:
        push    ecx
        mov     cl, bl
        test    cl, 32
        jnz     short ls32
        shld    edx, eax, cl
        shl     eax, cl
        pop     ecx
        ret
ls32:   mov     edx, eax
        xor     eax, eax
        shl     edx, cl
        pop     ecx
        ret
__U8RS:
        push    ecx
        mov     cl, bl
        test    cl, 32
        jnz     short rs32
        shrd    eax, edx, cl
        shr     edx, cl
        pop     ecx
        ret
rs32:   mov     eax, edx
        xor     edx, edx
        shr     eax, cl
        pop     ecx
        ret
__I8RS:
        push    ecx
        mov     cl, bl
        test    cl, 32
        jnz     short is32
        shrd    eax, edx, cl
        sar     edx, cl
        pop     ecx
        ret
is32:   mov     eax, edx
        sar     edx, 31
        sar     eax, cl
        pop     ecx
        ret

; void dbg_out(const char *, u32 n): to QEMU's debug console, port 0E9h
        public _dbg_out
_dbg_out:
        push    esi
        mov     esi, [esp + 8]
        mov     ecx, [esp + 12]
        mov     edx, 0E9h
        cld
        rep     outsb
        pop     esi
        ret

_TEXT ends
end
