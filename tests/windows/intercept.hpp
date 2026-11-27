#pragma once
BOOL WINAPI mapped_io_test_volume(HANDLE, LPWSTR, DWORD, LPDWORD, LPDWORD, LPDWORD, LPWSTR, DWORD);
LPVOID WINAPI mapped_io_test_map(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
BOOL WINAPI mapped_io_test_move(LPCWSTR, LPCWSTR, DWORD);
#define GetVolumeInformationByHandleW mapped_io_test_volume
#define MapViewOfFile mapped_io_test_map
#define MoveFileExW mapped_io_test_move
