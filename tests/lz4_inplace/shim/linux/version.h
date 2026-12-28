#ifndef SHIM_LINUX_VERSION_H
#define SHIM_LINUX_VERSION_H
#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + (c))
#define LINUX_VERSION_CODE KERNEL_VERSION(5, 4, 302)
#endif
