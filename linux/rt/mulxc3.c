/*
 * __mulxc3: complex long double multiply, which gcc calls for cpow*.
 * libgcc has it, but the host has no 32-bit libgcc, and musl's libc.so
 * must link without undefined symbols. The plain formula: no recovery
 * of infinities from NaN parts (C Annex G), as -fcx-limited-range.
 */
long double _Complex __mulxc3(long double a, long double b, long double c, long double d)
{
    long double _Complex r;

    __real__ r = a * c - b * d;
    __imag__ r = a * d + b * c;

    return r;
}
