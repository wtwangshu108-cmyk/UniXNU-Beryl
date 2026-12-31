#ifndef _BERYL_SHIM_LOG_H_
#define _BERYL_SHIM_LOG_H_

#include <stdarg.h>
#include <stdbool.h>
#include <sys/cdefs.h>

void hakios_vsay(bool late, const char *format, va_list args);

#define HAKIOS_DEFINE_SAY(enabled_expr) \
	static void say(const char *format, ...) __printflike(1, 2); \
	static void say(const char *format, ...) \
	{ \
		if (!(enabled_expr)) { \
			return; \
		} \
		va_list _ap; \
		va_start(_ap, format); \
		hakios_vsay(false, format, _ap); \
		va_end(_ap); \
	}

#endif
