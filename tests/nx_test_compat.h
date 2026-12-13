#pragma once
/* Compile exactly the production NX implementation and Win64 recovery
 * assembly, without bringing in the renderer or POSIX compatibility libs. */
#include <windows.h>
#include <memoryapi.h>
#include <stdint.h>
#define VirtualAlloc VirtualAllocFromApp
#define VirtualProtect VirtualProtectFromApp
#define ABI __attribute__((sysv_abi))
typedef unsigned long long sigjmp_buf[32];
extern __thread sigjmp_buf *runtime_fault_recover;
__attribute__((noreturn)) void spartanport_longjmp(unsigned long long buffer[32],int value);
int runtime_request_guest_stop(void);
void runtime_guest_stop_publish(void);
int runtime_guest_stop_requested(void);
unsigned long long *runtime_thread_entry_boundary(void);
