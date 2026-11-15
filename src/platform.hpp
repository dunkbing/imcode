#pragma once
// TARGET_OS_IPHONE everywhere: 1 on ios, 0 on every other platform
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#ifndef TARGET_OS_IPHONE
#define TARGET_OS_IPHONE 0
#endif
