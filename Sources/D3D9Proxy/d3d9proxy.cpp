// Far Cry VR - d3d9.dll proxy
//
// Sits between the game (CryRenderD3D9.dll) and the system d3d9.dll. When active it turns the
// game's legacy Direct3D 9 device into a Direct3D 9Ex device, because only 9Ex render targets
// can be shared with the D3D11 device the VR mod uses to hand frames to SteamVR. The engine's
// renderer creates its device long before the mod's CryGame.dll is loaded, so this has to happen
// here, on the way into d3d9.dll.
//
// 9Ex has no D3DPOOL_MANAGED either, so managed resources are emulated (d3d9managed.cpp: a system
// memory copy the game works on plus a DEFAULT-pool twin the GPU uses, uploaded again after every
// Reset), and the swap chain is forced into windowed mode, since the VR mod runs the game at the
// headset's render resolution which no monitor can display.
//
// The proxy is active when the game was started by the FarCryVR launcher (FCVR_D3D9EX=1 in the
// environment) or with -MOD:CryVR on the command line. Otherwise every export is forwarded to
// the system d3d9.dll untouched and the flat game behaves exactly as before.
//
// Only Direct3DCreate9 is intercepted; every other export is forwarded by d3d9forward.cpp.
// Diagnostics go to FarCryVR_d3d9.log next to FarCry.exe (only when active); FCVR_D3D9EX_LOG=1 logs
// every resource, FCVR_D3D9EX_MANAGED=0 turns the managed pool emulation off (plain DEFAULT pool).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#include "d3d9proxy.h"
#include "d3d9forward.h"
#include "d3d9managed.h"

namespace
{
	HMODULE g_systemD3D9 = nullptr;
	bool g_active = false;
	bool g_verbose = false;
	FILE* g_log = nullptr;
	IDirect3DDevice9Ex* g_device = nullptr;

	typedef IDirect3D9* (WINAPI* PFN_Direct3DCreate9)(UINT sdkVersion);
	typedef HRESULT (WINAPI* PFN_Direct3DCreate9Ex)(UINT sdkVersion, IDirect3D9Ex** ppD3D);
	PFN_Direct3DCreate9 g_systemCreate9 = nullptr;
	PFN_Direct3DCreate9Ex g_systemCreate9Ex = nullptr;

	bool g_dependenciesVerified = false;
	bool g_crySystemHookInstalled = false;

	typedef HMODULE (WINAPI* PFN_LoadLibraryA)(LPCSTR lpLibFileName);
	typedef HMODULE (WINAPI* PFN_LoadLibraryExA)(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags);
	PFN_LoadLibraryA g_origCrySystemLoadLibraryA = nullptr;
	PFN_LoadLibraryExA g_origCrySystemLoadLibraryExA = nullptr;
}

void Log(const char* format, ...)
{
	if (!g_active)
		return;
	if (!g_log)
	{
		g_log = fopen("FarCryVR_d3d9.log", "w");
		if (!g_log)
			return;
	}
	va_list args;
	va_start(args, format);
	vfprintf(g_log, format, args);
	va_end(args);
	fputc('\n', g_log);
	fflush(g_log);
}

bool PatchVTable(void* object, unsigned index, void* detour, void** original)
{
	void** vtable = *reinterpret_cast<void***>(object);
	if (vtable[index] == detour)
		return true;

	DWORD oldProtect = 0;
	if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &oldProtect))
	{
		Log("VirtualProtect on vtable slot %u failed: %lu", index, GetLastError());
		return false;
	}
	if (original)
		*original = vtable[index];
	vtable[index] = detour;
	VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
	return true;
}

bool Verbose()
{
	return g_verbose;
}

namespace
{
	// The VR render resolution is no display mode any monitor supports, and D3D9Ex windowed mode
	// never loses the device, so the engine is never allowed to go exclusive fullscreen.
	void ForceWindowed(D3DPRESENT_PARAMETERS& params, const char* where)
	{
		if (params.Windowed)
			return;

		Log("%s: forcing windowed mode (game asked for fullscreen %ux%u @ %u Hz)", where,
			params.BackBufferWidth, params.BackBufferHeight, params.FullScreen_RefreshRateInHz);
		params.Windowed = TRUE;
		params.FullScreen_RefreshRateInHz = 0;
		if (params.PresentationInterval != D3DPRESENT_INTERVAL_DEFAULT
			&& params.PresentationInterval != D3DPRESENT_INTERVAL_ONE
			&& params.PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE)
		{
			// the multi-vblank intervals only exist in fullscreen mode
			params.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
		}
	}

	// ---------------------------------------------------------------------------------------------
	// IDirect3DDevice9 hooks (vtable slot numbers follow the declaration order in d3d9.h)
	// ---------------------------------------------------------------------------------------------

	enum DeviceSlot
	{
		DeviceSlot_Release             = 2,
		DeviceSlot_Reset               = 16,
		DeviceSlot_CreateTexture       = 23,
		DeviceSlot_CreateVolumeTexture = 24,
		DeviceSlot_CreateCubeTexture   = 25,
		DeviceSlot_CreateVertexBuffer  = 26,
		DeviceSlot_CreateIndexBuffer   = 27,
		DeviceSlot_SetTexture          = 65,
	};

	typedef ULONG (STDMETHODCALLTYPE* PFN_Release)(IDirect3DDevice9Ex* self);
	typedef HRESULT (STDMETHODCALLTYPE* PFN_Reset)(IDirect3DDevice9Ex* self, D3DPRESENT_PARAMETERS* params);
	typedef HRESULT (STDMETHODCALLTYPE* PFN_SetTexture)(IDirect3DDevice9Ex* self, DWORD stage, IDirect3DBaseTexture9* texture);

	PFN_Release g_origDeviceRelease = nullptr;
	PFN_Reset g_origReset = nullptr;
	PFN_CreateTexture g_origCreateTexture = nullptr;
	PFN_CreateVolumeTexture g_origCreateVolumeTexture = nullptr;
	PFN_CreateCubeTexture g_origCreateCubeTexture = nullptr;
	PFN_CreateVertexBuffer g_origCreateVertexBuffer = nullptr;
	PFN_CreateIndexBuffer g_origCreateIndexBuffer = nullptr;
	PFN_SetTexture g_origSetTexture = nullptr;

	// Twins of released managed textures still hold device references; drop them before the game's
	// own Release, which may well be its last one, so the device really goes away with it.
	ULONG STDMETHODCALLTYPE Hook_DeviceRelease(IDirect3DDevice9Ex* self)
	{
		managed::ReleaseUnusedTwins();
		ULONG refs = g_origDeviceRelease(self);
		if (refs == 0 && self == g_device)
		{
			g_device = nullptr;
			Log("IDirect3DDevice9Ex destroyed");
		}
		return refs;
	}

	HRESULT STDMETHODCALLTYPE Hook_Reset(IDirect3DDevice9Ex* self, D3DPRESENT_PARAMETERS* params)
	{
		if (params)
			ForceWindowed(*params, "Reset");
		HRESULT hr = g_origReset(self, params);
		if (FAILED(hr))
		{
			Log("Reset failed: 0x%08lx", hr);
			return hr;
		}
		if (params)
			Log("Reset: %ux%u", params->BackBufferWidth, params->BackBufferHeight);
		// the contents of DEFAULT-pool resources are not guaranteed to survive a Reset
		managed::OnReset(self);
		return hr;
	}

	// D3D9Ex rejects D3DPOOL_MANAGED. Managed resources are emulated in d3d9managed.cpp (a system
	// memory copy the game works on plus a DEFAULT-pool twin the GPU uses). Should that fail for a
	// resource, it is created in the DEFAULT pool directly; such a texture gets D3DUSAGE_DYNAMIC to
	// stay lockable, and its contents do not survive a Reset.
	HRESULT STDMETHODCALLTYPE Hook_CreateTexture(IDirect3DDevice9Ex* self, UINT width, UINT height, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle)
	{
		if (pool != D3DPOOL_MANAGED)
			return g_origCreateTexture(self, width, height, levels, usage, format, pool, ppTexture, pSharedHandle);

		if (managed::Enabled() && ppTexture && SUCCEEDED(managed::CreateTexture(self, g_origCreateTexture, width, height, levels, usage, format, ppTexture)))
			return D3D_OK;

		HRESULT hr = g_origCreateTexture(self, width, height, levels, usage | D3DUSAGE_DYNAMIC, format, D3DPOOL_DEFAULT, ppTexture, pSharedHandle);
		if (FAILED(hr))
			hr = g_origCreateTexture(self, width, height, levels, usage, format, D3DPOOL_DEFAULT, ppTexture, pSharedHandle);
		if (FAILED(hr))
			Log("CreateTexture %ux%u levels %u usage 0x%lx format %d: MANAGED -> DEFAULT failed: 0x%08lx", width, height, levels, usage, format, hr);
		else
			Log("CreateTexture %ux%u levels %u usage 0x%lx format %d: MANAGED -> DEFAULT without a system copy", width, height, levels, usage, format);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE Hook_CreateVolumeTexture(IDirect3DDevice9Ex* self, UINT width, UINT height, UINT depth, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DVolumeTexture9** ppTexture, HANDLE* pSharedHandle)
	{
		if (pool != D3DPOOL_MANAGED)
			return g_origCreateVolumeTexture(self, width, height, depth, levels, usage, format, pool, ppTexture, pSharedHandle);

		if (managed::Enabled() && ppTexture && SUCCEEDED(managed::CreateVolumeTexture(self, g_origCreateVolumeTexture, width, height, depth, levels, usage, format, ppTexture)))
			return D3D_OK;

		HRESULT hr = g_origCreateVolumeTexture(self, width, height, depth, levels, usage | D3DUSAGE_DYNAMIC, format, D3DPOOL_DEFAULT, ppTexture, pSharedHandle);
		if (FAILED(hr))
			hr = g_origCreateVolumeTexture(self, width, height, depth, levels, usage, format, D3DPOOL_DEFAULT, ppTexture, pSharedHandle);
		if (FAILED(hr))
			Log("CreateVolumeTexture %ux%ux%u levels %u usage 0x%lx format %d: MANAGED -> DEFAULT failed: 0x%08lx", width, height, depth, levels, usage, format, hr);
		else
			Log("CreateVolumeTexture %ux%ux%u levels %u usage 0x%lx format %d: MANAGED -> DEFAULT without a system copy", width, height, depth, levels, usage, format);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE Hook_CreateCubeTexture(IDirect3DDevice9Ex* self, UINT edgeLength, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DCubeTexture9** ppTexture, HANDLE* pSharedHandle)
	{
		if (pool != D3DPOOL_MANAGED)
			return g_origCreateCubeTexture(self, edgeLength, levels, usage, format, pool, ppTexture, pSharedHandle);

		if (managed::Enabled() && ppTexture && SUCCEEDED(managed::CreateCubeTexture(self, g_origCreateCubeTexture, edgeLength, levels, usage, format, ppTexture)))
			return D3D_OK;

		HRESULT hr = g_origCreateCubeTexture(self, edgeLength, levels, usage | D3DUSAGE_DYNAMIC, format, D3DPOOL_DEFAULT, ppTexture, pSharedHandle);
		if (FAILED(hr))
			hr = g_origCreateCubeTexture(self, edgeLength, levels, usage, format, D3DPOOL_DEFAULT, ppTexture, pSharedHandle);
		if (FAILED(hr))
			Log("CreateCubeTexture %u levels %u usage 0x%lx format %d: MANAGED -> DEFAULT failed: 0x%08lx", edgeLength, levels, usage, format, hr);
		else
			Log("CreateCubeTexture %u levels %u usage 0x%lx format %d: MANAGED -> DEFAULT without a system copy", edgeLength, levels, usage, format);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE Hook_CreateVertexBuffer(IDirect3DDevice9Ex* self, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** ppBuffer, HANDLE* pSharedHandle)
	{
		if (pool != D3DPOOL_MANAGED)
			return g_origCreateVertexBuffer(self, length, usage, fvf, pool, ppBuffer, pSharedHandle);

		if (managed::Enabled() && ppBuffer && SUCCEEDED(managed::CreateVertexBuffer(self, g_origCreateVertexBuffer, length, usage, fvf, ppBuffer)))
			return D3D_OK;

		HRESULT hr = g_origCreateVertexBuffer(self, length, usage, fvf, D3DPOOL_DEFAULT, ppBuffer, pSharedHandle);
		if (FAILED(hr))
			Log("CreateVertexBuffer %u bytes usage 0x%lx: MANAGED -> DEFAULT failed: 0x%08lx", length, usage, hr);
		else
			Log("CreateVertexBuffer %u bytes usage 0x%lx: MANAGED -> DEFAULT without a system copy", length, usage);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE Hook_CreateIndexBuffer(IDirect3DDevice9Ex* self, UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DIndexBuffer9** ppBuffer, HANDLE* pSharedHandle)
	{
		if (pool != D3DPOOL_MANAGED)
			return g_origCreateIndexBuffer(self, length, usage, format, pool, ppBuffer, pSharedHandle);

		if (managed::Enabled() && ppBuffer && SUCCEEDED(managed::CreateIndexBuffer(self, g_origCreateIndexBuffer, length, usage, format, ppBuffer)))
			return D3D_OK;

		HRESULT hr = g_origCreateIndexBuffer(self, length, usage, format, D3DPOOL_DEFAULT, ppBuffer, pSharedHandle);
		if (FAILED(hr))
			Log("CreateIndexBuffer %u bytes usage 0x%lx format %d: MANAGED -> DEFAULT failed: 0x%08lx", length, usage, format, hr);
		else
			Log("CreateIndexBuffer %u bytes usage 0x%lx format %d: MANAGED -> DEFAULT without a system copy", length, usage, format);
		return hr;
	}

	// The GPU never samples the system copy of an emulated managed texture; bind its twin instead.
	HRESULT STDMETHODCALLTYPE Hook_SetTexture(IDirect3DDevice9Ex* self, DWORD stage, IDirect3DBaseTexture9* texture)
	{
		if (texture)
			texture = managed::ResolveTexture(self, texture);
		return g_origSetTexture(self, stage, texture);
	}

	void HookDevice(IDirect3DDevice9Ex* device)
	{
		PatchVTable(device, DeviceSlot_Release, (void*)&Hook_DeviceRelease, (void**)&g_origDeviceRelease);
		PatchVTable(device, DeviceSlot_Reset, (void*)&Hook_Reset, (void**)&g_origReset);
		PatchVTable(device, DeviceSlot_CreateTexture, (void*)&Hook_CreateTexture, (void**)&g_origCreateTexture);
		PatchVTable(device, DeviceSlot_CreateVolumeTexture, (void*)&Hook_CreateVolumeTexture, (void**)&g_origCreateVolumeTexture);
		PatchVTable(device, DeviceSlot_CreateCubeTexture, (void*)&Hook_CreateCubeTexture, (void**)&g_origCreateCubeTexture);
		PatchVTable(device, DeviceSlot_CreateVertexBuffer, (void*)&Hook_CreateVertexBuffer, (void**)&g_origCreateVertexBuffer);
		PatchVTable(device, DeviceSlot_CreateIndexBuffer, (void*)&Hook_CreateIndexBuffer, (void**)&g_origCreateIndexBuffer);
		PatchVTable(device, DeviceSlot_SetTexture, (void*)&Hook_SetTexture, (void**)&g_origSetTexture);
	}

	// ---------------------------------------------------------------------------------------------
	// IDirect3D9 hooks
	// ---------------------------------------------------------------------------------------------

	enum InterfaceSlot
	{
		InterfaceSlot_CreateDevice = 16,
	};

	typedef HRESULT (STDMETHODCALLTYPE* PFN_CreateDevice)(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE deviceType, HWND focusWindow, DWORD behaviorFlags, D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** ppDevice);
	PFN_CreateDevice g_origCreateDevice = nullptr;

	HRESULT STDMETHODCALLTYPE Hook_CreateDevice(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE deviceType, HWND focusWindow, DWORD behaviorFlags, D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** ppDevice)
	{
		if (!params || !ppDevice)
			return g_origCreateDevice(self, adapter, deviceType, focusWindow, behaviorFlags, params, ppDevice);

		D3DPRESENT_PARAMETERS exParams = *params;
		ForceWindowed(exParams, "CreateDevice");

		IDirect3DDevice9Ex* device = nullptr;
		HRESULT hr = self->CreateDeviceEx(adapter, deviceType, focusWindow, behaviorFlags, &exParams, nullptr, &device);
		if (FAILED(hr) || !device)
		{
			Log("CreateDeviceEx failed: 0x%08lx, falling back to a legacy D3D9 device (VR will not work)", hr);
			return g_origCreateDevice(self, adapter, deviceType, focusWindow, behaviorFlags, params, ppDevice);
		}

		// D3D9 hands adjusted presentation parameters back to the caller
		*params = exParams;

		HookDevice(device);
		g_device = device;
		*ppDevice = device;
		Log("Created IDirect3DDevice9Ex on adapter %u: %ux%u, back buffer format %d, behavior flags 0x%lx",
			adapter, exParams.BackBufferWidth, exParams.BackBufferHeight, exParams.BackBufferFormat, behaviorFlags);
		return hr;
	}

	// ---------------------------------------------------------------------------------------------
	// CryGame.dll & bundled dependency verification
	//
	// All VR mod binaries (FarCryVR.exe, d3d9.dll, and CryGame.dll) are statically linked against
	// the 32-bit C++ runtime (/MT), so no Visual C++ Redistributable installation is required.
	// However, if Mods\CryVR\Bin32\CryGame.dll or one of its bundled dependencies (openxr_loader.dll,
	// FFmpeg DLLs, or Universal CRT on unpatched Windows 7/8) is missing or fails to load,
	// CrySystem.dll would otherwise silently fall back to vanilla flat Bin32\CryGame.dll without
	// showing any error. We walk the PE import tables upfront and guard CrySystem.dll's LoadLibrary
	// calls so any load failure is reported explicitly.
	// ---------------------------------------------------------------------------------------------

	const char* const kVcRedistUrl = "https://aka.ms/vs/17/release/vc_redist.x86.exe";

	__declspec(noreturn) void FatalModLoadError(const char* title, const char* format, ...)
	{
		char message[1536] = {};
		va_list args;
		va_start(args, format);
		vsnprintf(message, sizeof(message) - 1, format, args);
		va_end(args);

		Log("FATAL: %s", message);
		MessageBoxA(nullptr, message, title, MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
		if (g_log)
		{
			fclose(g_log);
			g_log = nullptr;
		}
		ExitProcess(1);
	}

	void FormatWin32Error(DWORD errorCode, char* buffer, size_t bufferSize)
	{
		if (bufferSize == 0)
			return;
		buffer[0] = '\0';
		DWORD len = FormatMessageA(
			FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
			nullptr,
			errorCode,
			MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
			buffer,
			(DWORD)bufferSize,
			nullptr);
		if (len == 0)
		{
			len = FormatMessageA(
				FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
				nullptr,
				errorCode,
				0,
				buffer,
				(DWORD)bufferSize,
				nullptr);
		}
		while (len > 0 && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n' || buffer[len - 1] == ' '))
			buffer[--len] = '\0';
	}

	bool ContainsSubstringI(const char* haystack, const char* needle)
	{
		if (!haystack || !needle || !*needle)
			return false;
		const size_t needleLen = strlen(needle);
		for (const char* p = haystack; *p; ++p)
		{
			if (_strnicmp(p, needle, needleLen) == 0)
				return true;
		}
		return false;
	}

	bool IsVcRuntimeDllName(const char* dllName)
	{
		if (!dllName)
			return false;
		return _strnicmp(dllName, "vcruntime140", 12) == 0
			|| _strnicmp(dllName, "msvcp140", 8) == 0
			|| _strnicmp(dllName, "concrt140", 9) == 0
			|| _strnicmp(dllName, "vccorlib140", 11) == 0
			|| _stricmp(dllName, "ucrtbase.dll") == 0
			|| _strnicmp(dllName, "api-ms-win-crt-", 15) == 0;
	}

	bool GetLoadedModuleVersion(HMODULE module, char* outVersion, size_t outSize)
	{
		if (!module || !outVersion || outSize == 0)
			return false;
		outVersion[0] = '\0';

		HRSRC res = FindResourceA(module, MAKEINTRESOURCEA(1), RT_VERSION);
		if (!res)
			return false;
		DWORD resSize = SizeofResource(module, res);
		if (resSize < sizeof(VS_FIXEDFILEINFO))
			return false;
		HGLOBAL loaded = LoadResource(module, res);
		if (!loaded)
			return false;
		const BYTE* data = reinterpret_cast<const BYTE*>(LockResource(loaded));
		if (!data)
			return false;

		const DWORD searchLimit = resSize < 160 ? resSize : 160;
		for (DWORD offset = 0; offset + sizeof(VS_FIXEDFILEINFO) <= searchLimit; offset += 4)
		{
			const VS_FIXEDFILEINFO* info = reinterpret_cast<const VS_FIXEDFILEINFO*>(data + offset);
			if (info->dwSignature == 0xFEEF04BD)
			{
				snprintf(outVersion, outSize, "%u.%u.%u.%u",
					(unsigned)HIWORD(info->dwFileVersionMS),
					(unsigned)LOWORD(info->dwFileVersionMS),
					(unsigned)HIWORD(info->dwFileVersionLS),
					(unsigned)LOWORD(info->dwFileVersionLS));
				return true;
			}
		}
		return false;
	}

	const void* RvaToFilePtr(const BYTE* base, DWORD fileSize, const IMAGE_NT_HEADERS32* nt, DWORD rva, DWORD minSize)
	{
		const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
		for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
		{
			if (rva < section->VirtualAddress)
				continue;
			const DWORD delta = rva - section->VirtualAddress;
			if (delta >= section->SizeOfRawData || section->SizeOfRawData - delta < minSize)
				continue;
			if (section->PointerToRawData > fileSize || fileSize - section->PointerToRawData < delta + minSize)
				continue;
			return base + section->PointerToRawData + delta;
		}
		return nullptr;
	}

	const char* RvaToCString(const BYTE* base, DWORD fileSize, const IMAGE_NT_HEADERS32* nt, DWORD rva)
	{
		const char* str = reinterpret_cast<const char*>(RvaToFilePtr(base, fileSize, nt, rva, 1));
		if (!str)
			return nullptr;
		const size_t maxRem = (size_t)(base + fileSize - reinterpret_cast<const BYTE*>(str));
		for (size_t i = 0; i < maxRem; ++i)
		{
			if (str[i] == '\0')
				return str;
		}
		return nullptr;
	}

	void ReportMissingVcRuntime(const char* dllName, DWORD errorCode)
	{
		char winErr[256] = {};
		FormatWin32Error(errorCode, winErr, sizeof(winErr));
		FatalModLoadError(
			"Far Cry VR - Missing Microsoft Visual C++ Runtime",
			"Failed to start Far Cry VR because the required 32-bit (x86) Microsoft Visual C++ 2015-2022 Redistributable is not installed.\n\n"
			"Missing component: %s (Windows error %lu%s%s)\n\n"
			"Note: Far Cry is a 32-bit application, so the 32-bit (x86) Visual C++ Redistributable (vc_redist.x86.exe) must be installed even on 64-bit Windows.\n\n"
			"Download and install it from Microsoft:\n%s",
			dllName,
			errorCode,
			winErr[0] ? ": " : "",
			winErr,
			kVcRedistUrl);
	}

	void ReportOutdatedVcRuntime(const char* dllName, HMODULE loadedModule, const char* missingSymbol, const char* requiredBy)
	{
		char version[64] = {};
		const bool haveVer = GetLoadedModuleVersion(loadedModule, version, sizeof(version));
		FatalModLoadError(
			"Far Cry VR - Outdated Microsoft Visual C++ Runtime",
			"Failed to start Far Cry VR because the installed 32-bit (x86) Microsoft Visual C++ Redistributable is outdated.\n\n"
			"Module: %s%s%s%s\n"
			"Missing entry point: %s (required by %s)\n\n"
			"Please update to the latest 32-bit (x86) Microsoft Visual C++ 2015-2022 Redistributable (vc_redist.x86.exe):\n%s",
			dllName,
			haveVer ? " (installed version: " : "",
			haveVer ? version : "",
			haveVer ? ")" : "",
			missingSymbol,
			requiredBy,
			kVcRedistUrl);
	}

	void VerifyPeImports(const char* dllPath, const char* ownerName, const char* bin32Dir, int depth)
	{
		HANDLE file = CreateFileA(dllPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return;

		DWORD fileSize = GetFileSize(file, nullptr);
		HANDLE mapping = (fileSize >= sizeof(IMAGE_DOS_HEADER) && fileSize != INVALID_FILE_SIZE)
			? CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr)
			: nullptr;
		const BYTE* base = mapping ? reinterpret_cast<const BYTE*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) : nullptr;

		struct ScopedMapping
		{
			const BYTE* view;
			HANDLE map;
			HANDLE file;
			~ScopedMapping()
			{
				if (view) UnmapViewOfFile(view);
				if (map) CloseHandle(map);
				if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
			}
		} guard = { base, mapping, file };

		if (!base)
			return;

		const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || (DWORD)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS32) > fileSize)
			return;

		const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
			return;
		if ((DWORD)dos->e_lfanew + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + nt->FileHeader.SizeOfOptionalHeader
			+ (DWORD)nt->FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > fileSize)
			return;

		const IMAGE_DATA_DIRECTORY& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (importDir.VirtualAddress == 0 || importDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR))
			return;

		for (DWORD descRva = importDir.VirtualAddress; ; descRva += sizeof(IMAGE_IMPORT_DESCRIPTOR))
		{
			const IMAGE_IMPORT_DESCRIPTOR* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
				RvaToFilePtr(base, fileSize, nt, descRva, sizeof(IMAGE_IMPORT_DESCRIPTOR)));
			if (!desc || (desc->Name == 0 && desc->FirstThunk == 0))
				break;

			const char* importedDll = RvaToCString(base, fileSize, nt, desc->Name);
			if (!importedDll || !*importedDll)
				continue;

			char localCandidate[MAX_PATH] = {};
			snprintf(localCandidate, sizeof(localCandidate), "%s\\%s", bin32Dir, importedDll);
			const bool hasLocalFile = GetFileAttributesA(localCandidate) != INVALID_FILE_ATTRIBUTES;

			// Check a bundled dependency's own imports before LoadLibraryA so that a missing
			// system/CRT dependency under e.g. avcodec-60.dll is reported directly rather than as
			// an opaque failure in the parent DLL.
			if (depth == 0 && hasLocalFile && !GetModuleHandleA(importedDll) && _stricmp(importedDll, "d3d9.dll") != 0)
				VerifyPeImports(localCandidate, importedDll, bin32Dir, depth + 1);

			HMODULE dep = GetModuleHandleA(importedDll);
			if (!dep)
				dep = LoadLibraryA(hasLocalFile ? localCandidate : importedDll);
			if (!dep)
			{
				const DWORD err = GetLastError();
				if (IsVcRuntimeDllName(importedDll))
					ReportMissingVcRuntime(importedDll, err);

				char winErr[256] = {};
				FormatWin32Error(err, winErr, sizeof(winErr));
				FatalModLoadError(
					"Far Cry VR - Failed to Load Mod Dependency",
					"Failed to start Far Cry VR because '%s' (required by %s) could not be loaded.\n\n"
					"Windows error %lu%s%s",
					importedDll,
					ownerName,
					err,
					winErr[0] ? ": " : "",
					winErr);
			}

			const DWORD thunkStart = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
			if (thunkStart == 0)
				continue;

			for (DWORD thunkRva = thunkStart; ; thunkRva += sizeof(IMAGE_THUNK_DATA32))
			{
				const IMAGE_THUNK_DATA32* thunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(
					RvaToFilePtr(base, fileSize, nt, thunkRva, sizeof(IMAGE_THUNK_DATA32)));
				if (!thunk || thunk->u1.AddressOfData == 0)
					break;

				FARPROC proc = nullptr;
				char symbolLabel[256] = {};
				if (IMAGE_SNAP_BY_ORDINAL32(thunk->u1.Ordinal))
				{
					const WORD ordinal = (WORD)IMAGE_ORDINAL32(thunk->u1.Ordinal);
					proc = GetProcAddress(dep, MAKEINTRESOURCEA(ordinal));
					snprintf(symbolLabel, sizeof(symbolLabel), "ordinal #%u", (unsigned)ordinal);
				}
				else
				{
					const char* funcName = RvaToCString(base, fileSize, nt, thunk->u1.AddressOfData + sizeof(WORD));
					if (!funcName)
						continue;
					proc = GetProcAddress(dep, funcName);
					snprintf(symbolLabel, sizeof(symbolLabel), "%s", funcName);
				}

				if (!proc)
				{
					if (IsVcRuntimeDllName(importedDll))
						ReportOutdatedVcRuntime(importedDll, dep, symbolLabel, ownerName);

					FatalModLoadError(
						"Far Cry VR - Incompatible Mod Dependency",
						"Failed to start Far Cry VR because '%s' is missing required entry point '%s' (imported by %s).",
						importedDll,
						symbolLabel,
						ownerName);
				}
			}
		}
	}

	bool IsCryVrGameDllPath(const char* path)
	{
		return ContainsSubstringI(path, "CryVR") && ContainsSubstringI(path, "CryGame");
	}

	void ReportCryGameLoadFailure(const char* path, DWORD errorCode)
	{
		char winErr[256] = {};
		FormatWin32Error(errorCode, winErr, sizeof(winErr));
		FatalModLoadError(
			"Far Cry VR - Failed to Load VR Mod",
			"Failed to load the Far Cry VR game module:\n%s\n\n"
			"Windows error %lu%s%s\n\n"
			"Please verify that all Far Cry VR Mod files in Bin32 and Mods\\CryVR\\Bin32 are intact.",
			path ? path : "Mods\\CryVR\\Bin32\\CryGame.dll",
			errorCode,
			winErr[0] ? ": " : "",
			winErr);
	}

	HMODULE WINAPI Hook_CrySystem_LoadLibraryA(LPCSTR lpLibFileName)
	{
		HMODULE mod = g_origCrySystemLoadLibraryA(lpLibFileName);
		if (!mod && IsCryVrGameDllPath(lpLibFileName))
			ReportCryGameLoadFailure(lpLibFileName, GetLastError());
		return mod;
	}

	HMODULE WINAPI Hook_CrySystem_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
	{
		HMODULE mod = g_origCrySystemLoadLibraryExA(lpLibFileName, hFile, dwFlags);
		const bool dataOnly = (dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE | DONT_RESOLVE_DLL_REFERENCES)) != 0;
		if (!mod && !dataOnly && IsCryVrGameDllPath(lpLibFileName))
			ReportCryGameLoadFailure(lpLibFileName, GetLastError());
		return mod;
	}

	bool PatchModuleIAT(HMODULE module, const char* targetDll, const char* funcName, void* detour, void** original)
	{
		if (!module)
			return false;
		BYTE* base = reinterpret_cast<BYTE*>(module);
		const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			return false;
		const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE)
			return false;

		const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (dir.VirtualAddress == 0 || dir.Size == 0)
			return false;

		for (const IMAGE_IMPORT_DESCRIPTOR* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
			desc->Name != 0;
			++desc)
		{
			const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
			if (_stricmp(dllName, targetDll) != 0 || !desc->OriginalFirstThunk || !desc->FirstThunk)
				continue;

			const IMAGE_THUNK_DATA32* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + desc->OriginalFirstThunk);
			IMAGE_THUNK_DATA32* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);
			for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk)
			{
				if (IMAGE_SNAP_BY_ORDINAL32(origThunk->u1.Ordinal))
					continue;
				const IMAGE_IMPORT_BY_NAME* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
				if (strcmp(reinterpret_cast<const char*>(ibn->Name), funcName) != 0)
					continue;

				DWORD oldProtect = 0;
				if (!VirtualProtect(&iatThunk->u1.Function, sizeof(DWORD), PAGE_READWRITE, &oldProtect))
					return false;
				if (original && !*original)
					*original = reinterpret_cast<void*>((uintptr_t)iatThunk->u1.Function);
				iatThunk->u1.Function = (DWORD)(uintptr_t)detour;
				VirtualProtect(&iatThunk->u1.Function, sizeof(DWORD), oldProtect, &oldProtect);
				return true;
			}
		}
		return false;
	}

	void InstallCrySystemLoadHookOnce()
	{
		if (g_crySystemHookInstalled)
			return;
		HMODULE crySystem = GetModuleHandleA("CrySystem.dll");
		if (!crySystem)
			return;
		g_crySystemHookInstalled = true;
		if (PatchModuleIAT(crySystem, "KERNEL32.dll", "LoadLibraryA", (void*)&Hook_CrySystem_LoadLibraryA, (void**)&g_origCrySystemLoadLibraryA))
			Log("Installed CrySystem.dll LoadLibraryA guard");
		if (PatchModuleIAT(crySystem, "KERNEL32.dll", "LoadLibraryExA", (void*)&Hook_CrySystem_LoadLibraryExA, (void**)&g_origCrySystemLoadLibraryExA))
			Log("Installed CrySystem.dll LoadLibraryExA guard");
	}

	void VerifyModDependenciesOnce()
	{
		if (g_dependenciesVerified)
			return;
		g_dependenciesVerified = true;

		// Locate <InstallDir>\Bin32 and <InstallDir>\Mods\CryVR\Bin32\CryGame.dll from FarCry.exe.
		char exePath[MAX_PATH] = {};
		const DWORD exeLen = GetModuleFileNameA(nullptr, exePath, MAX_PATH);
		if (exeLen == 0 || exeLen >= MAX_PATH)
			return;

		char* lastSlash = strrchr(exePath, '\\');
		if (!lastSlash)
			lastSlash = strrchr(exePath, '/');
		if (!lastSlash)
			return;
		*lastSlash = '\0';

		char bin32Dir[MAX_PATH] = {};
		snprintf(bin32Dir, sizeof(bin32Dir), "%s", exePath);

		char installDir[MAX_PATH] = {};
		snprintf(installDir, sizeof(installDir), "%s", exePath);
		char* parentSlash = strrchr(installDir, '\\');
		if (!parentSlash)
			parentSlash = strrchr(installDir, '/');
		if (parentSlash && (_stricmp(parentSlash + 1, "Bin32") == 0 || _stricmp(parentSlash + 1, "Bin64") == 0))
			*parentSlash = '\0';

		char cryGamePath[MAX_PATH] = {};
		snprintf(cryGamePath, sizeof(cryGamePath), "%s\\Mods\\CryVR\\Bin32\\CryGame.dll", installDir);
		if (GetFileAttributesA(cryGamePath) == INVALID_FILE_ATTRIBUTES)
		{
			FatalModLoadError(
				"Far Cry VR - Mod Files Missing",
				"Failed to start Far Cry VR because the VR mod module was not found:\n%s\n\n"
				"Please reinstall Far Cry VR Mod or check if your antivirus quarantined CryGame.dll.",
				cryGamePath);
		}

		VerifyPeImports(cryGamePath, "CryGame.dll", bin32Dir, 0);
		Log("Verified C++ runtime and PE imports for %s", cryGamePath);
	}
}

// ---------------------------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------------------------

extern "C" IDirect3D9* WINAPI Direct3DCreate9(UINT sdkVersion)
{
	if (!g_systemCreate9)
		return nullptr;
	if (!g_active)
		return g_systemCreate9(sdkVersion);

	VerifyModDependenciesOnce();
	InstallCrySystemLoadHookOnce();

	IDirect3D9Ex* d3d = nullptr;
	HRESULT hr = g_systemCreate9Ex ? g_systemCreate9Ex(sdkVersion, &d3d) : E_NOTIMPL;
	if (FAILED(hr) || !d3d)
	{
		Log("Direct3DCreate9Ex failed: 0x%08lx, falling back to legacy Direct3D 9 (VR will not work)", hr);
		return g_systemCreate9(sdkVersion);
	}

	PatchVTable(d3d, InterfaceSlot_CreateDevice, (void*)&Hook_CreateDevice, (void**)&g_origCreateDevice);
	Log("Created IDirect3D9Ex (SDK version %u)", sdkVersion);
	return d3d;
}

// The device the game's renderer created, once it exists. Used by the VR mod's CryGame.dll, which
// is loaded after the renderer initialized and therefore cannot hook device creation itself.
extern "C" IDirect3DDevice9Ex* FarCryVR_GetDevice()
{
	return g_device;
}

extern "C" BOOL FarCryVR_IsActive()
{
	return g_active ? TRUE : FALSE;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		DisableThreadLibraryCalls(instance);
		managed::Initialize();

		char path[MAX_PATH];
		UINT length = GetSystemDirectoryA(path, MAX_PATH);
		if (length == 0 || length >= MAX_PATH - 10)
			return FALSE;
		strcat(path, "\\d3d9.dll");
		g_systemD3D9 = LoadLibraryA(path);
		if (!g_systemD3D9)
			return FALSE;

		g_systemCreate9 = (PFN_Direct3DCreate9)GetProcAddress(g_systemD3D9, "Direct3DCreate9");
		g_systemCreate9Ex = (PFN_Direct3DCreate9Ex)GetProcAddress(g_systemD3D9, "Direct3DCreate9Ex");
		// everything else is forwarded to the system d3d9.dll untouched (d3d9forward.cpp)
		ResolveForwardedExports(g_systemD3D9);

		char value[8] = {};
		if (GetEnvironmentVariableA("FCVR_D3D9EX", value, sizeof(value)) && value[0] == '1')
			g_active = true;
		if (GetEnvironmentVariableA("FCVR_D3D9EX_LOG", value, sizeof(value)) && value[0] == '1')
			g_verbose = true;
		if (GetEnvironmentVariableA("FCVR_D3D9EX_MANAGED", value, sizeof(value)) && value[0] == '0')
			managed::SetEnabled(false);

		if (!g_active)
		{
			// also cover launching FarCry.exe -MOD:CryVR by hand
			const char* commandLine = GetCommandLineA();
			for (const char* p = commandLine; *p; ++p)
			{
				if (_strnicmp(p, "-MOD:CryVR", 10) == 0)
				{
					g_active = true;
					break;
				}
			}
		}

		if (g_active)
		{
			// The hooks live in the vtables of the runtime's own classes and in the private data of
			// every emulated resource, so this DLL must stay mapped for as long as the process lives,
			// even if the renderer DLL that imported it gets unloaded first.
			HMODULE self = nullptr;
			if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCSTR>(&DllMain), &self))
				Log("Pinning the proxy in memory failed: %lu", GetLastError());
		}

		Log("Far Cry VR d3d9.dll proxy active, system d3d9.dll loaded from %s", path);
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		managed::Shutdown();
		if (g_device)
			Log("Proxy unloading while the game's IDirect3DDevice9Ex is still alive (leaked)");
		if (g_log)
		{
			fclose(g_log);
			g_log = nullptr;
		}
	}
	return TRUE;
}
