#ifndef MATTE_SB_CONFIG_H_
#define MATTE_SB_CONFIG_H_

#define SB_API_VERSION 16
#if defined(__aarch64__)
#define SB_IS_ARCH_ARM64 1
#else
#define SB_IS_ARCH_X64 1
#endif
#define SB_IS_64_BIT 1
#define SB_IS_LITTLE_ENDIAN 1
#define SB_SIZE_OF_POINTER 8
#define SB_SIZE_OF_LONG 8
#define SB_IS_WCHAR_T_UTF32 1
#define SB_HAS_SSIZE_T 1
#define SB_HAS_SYS_TYPES_H 1
#define SB_HAS_QUIRK_NO_FFS 0
#define SB_EXPORT_PLATFORM __attribute__((visibility("default")))
#define SB_IMPORT_PLATFORM
#define SB_NORETURN __attribute__((noreturn))
#define SB_DEPRECATED(FUNC) FUNC __attribute__((deprecated))
#define SB_LIKELY(x) __builtin_expect(!!(x), 1)
#define SB_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define SB_PRINTF_FORMAT(format_param, dots_param) \
  __attribute__((format(printf, format_param, dots_param)))
#define SB_FUNCTION __PRETTY_FUNCTION__
#define SB_ALIGNAS(byte_alignment) alignas(byte_alignment)
#define SB_ALIGNOF(type) alignof(type)

#endif  // MATTE_SB_CONFIG_H_
