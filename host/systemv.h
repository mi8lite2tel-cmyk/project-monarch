// Semaphores and shared memory of System V. Android has none of them, and Steam's processes need both.
#pragma once
#include "kernel.h"

struct sembuf;
struct timespec;

namespace host {

long semaphoreGet(int key, int count, int flags);
long semaphoreOperate(int id, const sembuf* operations, size_t count, const timespec* timeout);
long semaphoreControl(int id, int number, int command, unsigned long argument);

long memoryGet(int key, size_t size, int flags);
long memoryAttach(int id, const void* address, int flags);
long memoryDetach(const void* address);
long memoryControl(int id, int command, void* argument);

}  // namespace host
