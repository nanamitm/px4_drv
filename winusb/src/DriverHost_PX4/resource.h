// resource.h

#pragma once

#include <windows.h>
#include "../common/version.h"

#define VER_COMMENTS_STR		""
#define VER_COMPANYNAME_STR		"nns779"
#define VER_FILEDESCRIPTION_STR		"PX4 Device Driver (WinUSB)"
#define VER_INTERNALNAME_STR		"DriverHost_PX4.exe"
#define VER_LEGALCOPYRIGHT_STR		""
#define VER_LEGALTRADEMARKS_STR		""
#define VER_ORIGINALFILENAME_STR	VER_INTERNALNAME_STR
#define VER_PRIVATEBUILD_STR		""
#define VER_PRODUCTNAME_STR		"DriverHost_PX4"
#define VER_SPECIALBUILD_STR		""

#if defined(_DEBUG)
#define VER_FLAGS	VS_FF_PRERELEASE | VS_FF_DEBUG
#elif defined(_DEBUG_MSG)
#define VER_FLAGS	VS_FF_PRERELEASE
#else
#define VER_FLAGS	0
#endif

#define IDR_DT295_DIRECT_FIRMWARE 101
#define IDR_DT295_SOURCE_FIRMWARE 102
#define IDR_XZ3_BOOTSTRAP 103
#define IDR_XZ3_RUNTIME 104
#define IDR_XZ3_HOOK 105
#define IDR_DT295_PREFETCH_FIRMWARE 106
