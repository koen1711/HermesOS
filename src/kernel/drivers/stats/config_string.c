// The build configuration as a plain string in the kernel ELF, so `strings OS` shows what a binary was built with.
// It lives in a non-allocated section: nothing is loaded at run time and no code or data moves because of it.
// With HERMES_KSTAT the same string is also reported by /dev/kstat.
__asm__(".pushsection .hermes_config, \"\", @progbits\n"
        ".asciz \"hermes-config " HERMES_CONFIG_STRING "\"\n"
        ".popsection\n");
