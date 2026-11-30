#ifndef __COMMON_HPP__
#define __COMMON_HPP__

#include <cstddef>
#include <cstdint>
#ifdef _MSC_VER
	#include <Uefi/UefiBaseType.h>
#elif __GNUC__
	#include <efi/efi.h>
#endif

// BaseHdr/stdint.h (the clang build) already defines raw_diff, raw_offset
// and mem_after for C++; MSVC builds get them here.
#ifndef RAW_OFFSET

// We need UINT64 handling because of use cases
// like EFI_PHYSICAL_ADDRESS. The helpers below take pointers (data or
// function) and integer addresses alike; a tiny local trait keeps them
// free of the C++ library (the clang build is freestanding).
namespace xe_detail {
template <typename T> struct is_ptr { static constexpr bool value = false; };
template <typename T> struct is_ptr<T*> { static constexpr bool value = true; };
template <typename T> struct is_ptr<T* const> { static constexpr bool value = true; };
template <typename T> struct is_ptr<T* volatile> { static constexpr bool value = true; };
}

// raw_diff for pointers and uint64_t
template <typename T>
std::ptrdiff_t raw_diff(T p1, T p2)
{
    if constexpr (xe_detail::is_ptr<T>::value)
        return reinterpret_cast<const unsigned char*>(p1) - reinterpret_cast<const unsigned char*>(p2);
    else
        return static_cast<std::ptrdiff_t>(p1 - p2);
}

// raw_offset: add byte offset to pointer or integer address
template <typename T, typename U>
T raw_offset(U p1, std::ptrdiff_t offset)
{
    uintptr_t base;
    if constexpr (xe_detail::is_ptr<U>::value)
        base = reinterpret_cast<uintptr_t>(p1);
    else
        base = static_cast<uintptr_t>(p1);
    if constexpr (xe_detail::is_ptr<T>::value)
        return reinterpret_cast<T>(base + offset);
    else
        return static_cast<T>(base + offset);
}

// mem_after: get next element
template <typename T>
T mem_after(T p1)
{
    return p1 + 1;
}

#endif // RAW_OFFSET

// Macros for the same
#define RAW_OFFSET(type, x, offset)  (type)((size_t)x + offset)
#define RAW_DIFF(p1,p2) ((intptr_t)p1 - (intptr_t)p2)
#define MEM_AFTER(type, p) ((type)(&(p)[1]))

#define DIV_ROUND_UP(x, y) \
	((x + y - 1) / y)

#define ALIGN_UP(x, y) (DIV_ROUND_UP(x,y)*y)

#endif // __COMMON_HPP__