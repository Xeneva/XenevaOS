/*
 * DCL variadic trampolines, x86_64 (Microsoft x64 ABI). The AArch64
 * version is dcl_va_trampoline.s.
 *
 * device_create(class, parent, devt, drvdata, fmt, ...) hands its
 * arguments to device_create_Call(class, parent, devt, drvdata, fmt,
 * reg_save) where reg_save is the array of 8 byte argument slots: here
 * the caller's home space (rcx, rdx, r8, r9 stored back) followed by its
 * stack arguments, so reg_save + 40 is the first variadic argument, the
 * same contract as the AArch64 register save area.
 */

.intel_syntax noprefix
.text

.global device_create
device_create:
	mov qword ptr [rsp + 8], rcx
	mov qword ptr [rsp + 16], rdx
	mov qword ptr [rsp + 24], r8
	mov qword ptr [rsp + 32], r9
	lea rax, [rsp + 8]			/* reg_save: slot of argument 0 */
	sub rsp, 56					/* home space + two stack arguments, aligned */
	mov r10, qword ptr [rsp + 56 + 40]
	mov qword ptr [rsp + 32], r10	/* fmt */
	mov qword ptr [rsp + 40], rax	/* reg_save */
	call device_create_Call
	add rsp, 56
	ret
