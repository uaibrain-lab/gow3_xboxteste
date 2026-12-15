#pragma once
/* MinGW has no fileapifromapp.h. For tests outside an app container the
 * FromApp functions are the plain Win32 ones. Never used by the product. */
#include <windows.h>
#define CreateFile2FromAppW(name,access,share,creation,params) CreateFile2(name,access,share,creation,params)
#define CreateDirectoryFromAppW CreateDirectoryW
#define RemoveDirectoryFromAppW RemoveDirectoryW
#define DeleteFileFromAppW DeleteFileW
#define GetFileAttributesExFromAppW GetFileAttributesExW
#define FindFirstFileExFromAppW FindFirstFileExW
/* Also absent from MinGW's processthreadsapi.h; names are diagnostics only. */
#define SetThreadDescription(thread,name) ((void)(thread),(void)(name),E_NOTIMPL)
#define GetThreadDescription(thread,out) ((void)(thread),(void)(out),E_NOTIMPL)
