#pragma once
/* Compiles the production stop mechanism and Win64 recovery assembly without
 * the renderer or the rest of the runtime. */
#include <windows.h>
#include <stdint.h>
#define ABI __attribute__((sysv_abi))
typedef unsigned long long sigjmp_buf[32];
extern __thread sigjmp_buf *runtime_fault_recover;
__attribute__((noreturn)) void spartanport_longjmp(unsigned long long buffer[32],int value);
int runtime_request_guest_stop(void);
