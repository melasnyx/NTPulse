#pragma once

#include <stdint.h>

// Keep the schedule and last firing date in one atomic NVS value.
constexpr uint64_t encodeAlarmSchedule(int32_t minute, bool daily, uint32_t lastDay) {
  return (static_cast<uint64_t>(lastDay) << 12) |
         (daily ? 0x800ULL : 0ULL) | static_cast<uint64_t>(minute + 1);
}

constexpr int32_t alarmScheduleMinute(uint64_t value) {
  return static_cast<int32_t>(value & 0x7ffULL) - 1;
}

constexpr bool alarmScheduleDaily(uint64_t value) {
  return (value & 0x800ULL) != 0;
}

constexpr uint64_t alarmScheduleLastDay(uint64_t value) {
  return value >> 12;
}

constexpr bool validAlarmSchedule(uint64_t value) {
  return alarmScheduleMinute(value) < 24 * 60 &&
         (alarmScheduleLastDay(value) == 0 ||
          (alarmScheduleLastDay(value) >= 512 &&
           alarmScheduleLastDay(value) <= 9999ULL * 512 + 365 &&
           alarmScheduleLastDay(value) % 512 < 366)) &&
         (alarmScheduleDaily(value) || alarmScheduleLastDay(value) == 0) &&
         (alarmScheduleMinute(value) >= 0 ||
          (!alarmScheduleDaily(value) && alarmScheduleLastDay(value) == 0));
}

constexpr bool alarmScheduleDue(int32_t minute, bool daily, uint32_t lastDay,
                                int32_t currentMinute, uint32_t currentDay) {
  return minute >= 0 && minute == currentMinute && (!daily || currentDay > lastDay);
}
