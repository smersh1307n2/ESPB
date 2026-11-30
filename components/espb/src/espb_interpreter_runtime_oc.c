#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
#define ESPB_XTENSA_DISPATCH_TO(target_) \
    do { \
        void *dispatch_target_ = (target_); \
        __asm__ volatile ("jx %0" :: "a" (dispatch_target_) : "memory"); \
        __builtin_unreachable(); \
    } while (0)

#define DISPATCH() \
    do { \
        opcode = *pc++; \
        ESPB_XTENSA_DISPATCH_TO(dispatch_table[opcode]); \
    } while (0)

#define DISPATCH_CHECK() \
    do { \
        if (!(pc < instructions_end_ptr)) { \
            goto interpreter_loop_end; \
        } \
        ESPB_XTENSA_DISPATCH_TO(dispatch_table[*pc++]); \
    } while (0)
#else
#define DISPATCH() \
    do { opcode = *pc++; goto *dispatch_table[opcode]; } while (0)

#define DISPATCH_CHECK() \
    do { \
        if (!(pc < instructions_end_ptr)) { \
            goto interpreter_loop_end; \
        } \
        goto *dispatch_table[*pc++]; \
    } while (0)
#endif