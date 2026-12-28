#ifndef SHIM_LINUX_LINKAGE_H
#define SHIM_LINUX_LINKAGE_H
#define SYM_FUNC_START(name) .global name; .type name, %function; name:
#define SYM_FUNC_END(name)   .size name, .-name
#define SYM_L_LOCAL
#define SYM_INNER_LABEL(name, vis) .global name; name:
#endif
