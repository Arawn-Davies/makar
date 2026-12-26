#include <string.h>

void* memset(void* bufptr, int value, size_t size) {
	void* dst = bufptr;
	size_t words = size / 4, rest = size % 4;
	unsigned int fill = (unsigned char) value * 0x01010101u;
	asm volatile ("rep stosl" : "+D"(dst), "+c"(words) : "a"(fill) : "memory");
	asm volatile ("rep stosb" : "+D"(dst), "+c"(rest) : "a"(fill) : "memory");
	return bufptr;
}
