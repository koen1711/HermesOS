#ifndef HARDWARE_MEMORY_PAGE_MODE_H
#define HARDWARE_MEMORY_PAGE_MODE_H

#include <os/stdbool.h>

#define HUGE_PAGE_SIZE 0x200000ULL
#define HUGE_PAGE_MASK (~(HUGE_PAGE_SIZE - 1))
#define PAGES_PER_HUGE_PAGE 512

static inline bool kernel_huge_pages()
{
#ifdef HERMES_PAGE_SIZE_4K
    return false;
#else
    return true;
#endif
}

static inline bool user_huge_pages()
{
    return kernel_huge_pages();
}

#endif //HARDWARE_MEMORY_PAGE_MODE_H
