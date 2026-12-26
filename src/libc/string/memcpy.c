#include <string.h>

void* memcpy(void* restrict dstptr, const void* restrict srcptr, size_t size) {
	/* String instructions rather than a loop: whole frames go through here. */
	void* dst = dstptr;
	size_t words = size / 4, rest = size % 4;
	asm volatile ("rep movsl" : "+D"(dst), "+S"(srcptr), "+c"(words) : : "memory");
	asm volatile ("rep movsb" : "+D"(dst), "+S"(srcptr), "+c"(rest) : : "memory");
	return dstptr;
}
