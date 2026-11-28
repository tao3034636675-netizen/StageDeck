#pragma once

#include <windows.h>

#include <string>

namespace stagedeck::visual {

// Executes a synchronous Win32 OLE drag-and-drop operation carrying CF_HDROP for one file or directory,
// allowing direct dragging from StageDeck Liquid Glass drawers straight into Agent apps (Antigravity, Chrome, Cursor, etc.).
bool startOleFileDrag(const std::wstring& filePath);

// Copies a file path (CF_HDROP) AND, if the file is an image, decodes it to CF_DIB onto the system clipboard
// so a single click lets the user press Ctrl+V directly inside Agent chat inputs.
bool copyFileAndImageToClipboard(const std::wstring& filePath, bool& outIncludedBitmap, HWND ownerHwnd = nullptr);

} // namespace stagedeck::visual
