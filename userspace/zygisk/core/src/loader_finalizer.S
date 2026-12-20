/* Capture the bootstrap tail-call's external continuation before native retirement. */
.section .note.GNU-stack,"",%progbits
.text
.balign 4
.global zygisk_finalize_loader
.type zygisk_finalize_loader, %function
.hidden yz_finalize_native_loader
.hidden yukilinker_ret_ctx
#if defined(__aarch64__)
zygisk_finalize_loader:
    hint #34
    adrp x16, yukilinker_ret_ctx
    add x16, x16, :lo12:yukilinker_ret_ctx
    stp x19, x20, [x16, #0]
    stp x21, x22, [x16, #16]
    stp x23, x24, [x16, #32]
    stp x25, x26, [x16, #48]
    stp x27, x28, [x16, #64]
    stp x29, x30, [x16, #80]
    mov x17, sp
    str x17, [x16, #96]
    stp d8, d9, [x16, #104]
    stp d10, d11, [x16, #120]
    stp d12, d13, [x16, #136]
    stp d14, d15, [x16, #152]
    b yz_finalize_native_loader
#elif defined(__arm__)
.syntax unified
.arm
zygisk_finalize_loader:
    ldr r12, 2f
1:  add r12, pc, r12
    stmia r12!, {r4-r11}
    str lr, [r12], #4
    str sp, [r12], #4
    vstmia r12, {d8-d15}
    b yz_finalize_native_loader
.balign 4
2:  .word yukilinker_ret_ctx - (1b + 8)
#endif
.size zygisk_finalize_loader, .-zygisk_finalize_loader

#if defined(__aarch64__)
#define YUKI_FEATURE_BTI 0
#define YUKI_FEATURE_PAC 0
#if defined(__ARM_FEATURE_BTI_DEFAULT) && __ARM_FEATURE_BTI_DEFAULT
#undef YUKI_FEATURE_BTI
#define YUKI_FEATURE_BTI 1
#endif
#if defined(__ARM_FEATURE_PAC_DEFAULT) && __ARM_FEATURE_PAC_DEFAULT
#undef YUKI_FEATURE_PAC
#define YUKI_FEATURE_PAC 2
#endif
#if YUKI_FEATURE_BTI | YUKI_FEATURE_PAC
.section .note.gnu.property, "a"
.balign 8
.long 4
.long 0x10
.long 5
.asciz "GNU"
.long 0xc0000000
.long 4
.long YUKI_FEATURE_BTI | YUKI_FEATURE_PAC
.long 0
#endif
#endif
