#pragma once

#include <nuttx/config.h>

#include <debug.h>

#ifdef CONFIG_DAQ1000_DVM_LOG_ERROR
#define dvmerror(tag, format, ...) _err("[" tag "] " format, ##__VA_ARGS__)
#else
#define dvmerror _none
#endif

#ifdef CONFIG_DAQ1000_DVM_LOG_WARN
#define dvmwarn(tag, format, ...) _warn("[" tag "] " format, ##__VA_ARGS__)
#else
#define dvmwarn _none
#endif

#ifdef CONFIG_DAQ1000_DVM_LOG_INFO
#define dvminfo(tag, format, ...) _info("[" tag "] " format, ##__VA_ARGS__)
#else
#define dvminfo _none
#endif

#ifdef CONFIG_DAQ1000_DVM_LOG_DEBUG
#define dvmdebug(tag, format, ...) _info("[" tag "] " format, ##__VA_ARGS__)
#else
#define dvmdebug(tag, format, ...) _none("[" tag "] " format, ##__VA_ARGS__)
#endif
