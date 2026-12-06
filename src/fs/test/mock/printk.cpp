#include <cstdarg>
#include <cstdio>

extern "C" void printk(const char *fmt, ...)
{
    std::va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
}
