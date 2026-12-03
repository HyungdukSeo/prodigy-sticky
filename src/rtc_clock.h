#pragma once

#include <cstddef>

void rtcBegin();
void rtcSyncFromNtp();
bool rtcIsTimeValid();
void rtcFormatHHMM(char* buf, size_t len);
void rtcFormatDate(char* buf, size_t len);
