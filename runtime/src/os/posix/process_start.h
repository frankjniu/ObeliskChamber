// SPDX-License-Identifier: GPL-3.0-or-later
// What a new thread starts with on Linux. The kernel gives it the processors and the nice value of the thread that makes it; Windows gives it
// those of the process. The game's own threads are narrowed and re-prioritised one by one (kernel/sched.cpp), so a worker made by one of them
// must not start with its creator's values: thread.cpp starts every thread of the program with the ones kept here.
#pragma once
#include <sched.h>

#include <cstdint>

namespace nxrt::os::posix {

cpu_set_t process_cpus();                     // the processors the process may use: those it was started with, or process_set_affinity's
bool set_process_cpus(const cpu_set_t& set);  // for every thread there is and those to come; false when the calling thread may not have them
int process_nice();                           // the nice value of Priority::Normal: the one it was started with, moved by process_set_priority
// The calling thread, just made, takes both over. Processors other than its maker's were given to it on purpose (a thread attribute): they stay.
void start_as_the_process(const cpu_set_t& maker);
bool move_process_nice(int shift);            // to the starting value + shift, with every thread there is; false when it may not be raised

}  // namespace nxrt::os::posix
