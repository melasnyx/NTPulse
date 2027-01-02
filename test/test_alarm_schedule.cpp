#include "alarm_schedule.h"

constexpr uint32_t day = 2027 * 512 + 1;
constexpr uint64_t daily = encodeAlarmSchedule(6 * 60 + 45, true, day);
constexpr uint64_t once = encodeAlarmSchedule(23 * 60 + 59, false, 0);

static_assert(validAlarmSchedule(daily), "daily schedule must be valid");
static_assert(alarmScheduleMinute(daily) == 405 && alarmScheduleDaily(daily) &&
              alarmScheduleLastDay(daily) == day, "daily schedule must survive serialization");
static_assert(validAlarmSchedule(once) && alarmScheduleMinute(once) == 1439 &&
              !alarmScheduleDaily(once), "one-time schedule must survive serialization");
static_assert(validAlarmSchedule(encodeAlarmSchedule(-1, false, 0)), "cancelled alarm must be valid");
static_assert(!validAlarmSchedule(encodeAlarmSchedule(1440, false, 0)), "invalid time must fail");
static_assert(!validAlarmSchedule(encodeAlarmSchedule(-1, true, 0)), "cancelled daily alarm must fail");
static_assert(!validAlarmSchedule(encodeAlarmSchedule(405, false, day)), "one-time alarm cannot have a firing date");
static_assert(!validAlarmSchedule(encodeAlarmSchedule(405, true, 2027 * 512 + 366)), "invalid day must fail");
static_assert(alarmScheduleDue(405, true, 0, 405, day), "daily alarm must fire at its time");
static_assert(!alarmScheduleDue(405, true, day, 405, day), "daily alarm must not repeat on the same day");
static_assert(!alarmScheduleDue(405, true, day, 405, day - 1), "clock rollback must not repeat the alarm");
static_assert(alarmScheduleDue(405, true, day, 405, day + 1), "daily alarm must fire on the next day");
static_assert(alarmScheduleDue(405, true, 2027 * 512 + 364, 405, 2028 * 512), "daily alarm must fire in a new year");
static_assert(!alarmScheduleDue(405, true, day, 406, day + 1), "other minutes must not fire");
static_assert(alarmScheduleDue(405, false, 0, 405, day), "one-time alarm must still fire");
static_assert(!alarmScheduleDue(-1, false, 0, 405, day), "cancelled alarm must not fire");
