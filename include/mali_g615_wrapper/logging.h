#pragma once

#if defined(MALI_PLATFORM_ANDROID) || defined(__ANDROID__)
#include <android/log.h>
#define MALI_LOG_TAG "MaliG615Vk"
#define MALI_LOGI(...) __android_log_print(ANDROID_LOG_INFO, MALI_LOG_TAG, __VA_ARGS__)
#define MALI_LOGW(...) __android_log_print(ANDROID_LOG_WARN, MALI_LOG_TAG, __VA_ARGS__)
#define MALI_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, MALI_LOG_TAG, __VA_ARGS__)
#else
#include <cstdio>
#define MALI_LOGI(fmt, ...) std::fprintf(stdout, "[I][MaliG615Vk] " fmt "\n", ##__VA_ARGS__)
#define MALI_LOGW(fmt, ...) std::fprintf(stderr, "[W][MaliG615Vk] " fmt "\n", ##__VA_ARGS__)
#define MALI_LOGE(fmt, ...) std::fprintf(stderr, "[E][MaliG615Vk] " fmt "\n", ##__VA_ARGS__)
#endif
