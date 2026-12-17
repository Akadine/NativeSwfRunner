#pragma once

#include <QtCore/QString>
#include <QtCore/qglobal.h>

#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
#define NSR_TRACE_ENABLED(name) qEnvironmentVariableIsSet(name)
#define NSR_TRACE_VALUE(name) qEnvironmentVariable(name)
#else
#define NSR_TRACE_ENABLED(name) false
#define NSR_TRACE_VALUE(name) QString{}
#endif

#if defined(NSR_ENABLE_TIMING) && NSR_ENABLE_TIMING
#define NSR_TIMING_ENABLED(name) qEnvironmentVariableIsSet(name)
#else
#define NSR_TIMING_ENABLED(name) false
#endif
