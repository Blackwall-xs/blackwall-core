; SPDX-License-Identifier: GPL-3.0-or-later
;
; Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
; Register-faithful entry for QueryApiImpl.
;
; The title's start-up contract: it calls QueryApiImpl(api, iid, out) and
; then, without reloading the volatile registers, calls slot 4 of the
; returned table with the same rdx (iid) and r8 (out), and re-reads the
; table pointer from *r8. The real runtime answers with rdx and r8
; preserved. QueryApiImplBody below is a normal C++ function and clobbers
; both, so this wrapper spills them to its own frame and restores them
; across the call. rcx and rax pass through untouched.

.code
extern QueryApiImplBody:proc

QueryApiImpl PROC FRAME
    push    rbp
    .pushreg rbp
    mov     rbp, rsp
    .setframe rbp, 0
    sub     rsp, 30h
    .allocstack 30h
    .endprolog
    mov     [rbp-10h], rdx          ; the iid the title passed
    mov     [rbp-8h], r8            ; the out slot the title re-reads; kept
                                    ; above the callee's 32-byte shadow space,
                                    ; since rbp-18h is QueryApiImplBody's r9
                                    ; home slot and the body may spill its
                                    ; incoming r9 (the trace caller) there
    mov     r9, [rbp+8]             ; the caller's return address, for the trace
    call    QueryApiImplBody        ; C++ body; may clobber rdx/r8
    mov     rdx, [rbp-10h]
    mov     r8,  [rbp-8h]
    leave
    ret
QueryApiImpl ENDP
END
