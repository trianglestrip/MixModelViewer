// Small viewer utilities extracted from main.cpp: process RSS probe,
// property dumping, CPU tile-visibility count, HUD file-list scanning, the
// child-process conversion job record, and the usage/pause helpers.
#pragma once

#include "fvm_format.h"
#include "property_query.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

double processRssMb();
void printProperties(const gpu::PropertyQuery& pq, uint32_t id);
uint32_t countVisibleTiles(const fvm::Model& model, const float frustum[24]);

// One loadable entry in the HUD file list.
struct ModelEntry
{
    std::string path;  // absolute path
    std::string label; // display name
    bool isFbx = false;
};

std::vector<ModelEntry> scanModelDirectory(const std::string& dir, bool fbx);

// Child-process FBX conversion job, polled from the frame loop so the window
// stays responsive while fbx2fvm.exe runs.
struct ConvertJob
{
    PROCESS_INFORMATION pi{};
    std::string outputPath;
    bool active = false;
};

// Keep the console window open long enough to read the usage/error message
// when the exe is started by double click or drag & drop: the console dies
// with the process, so a bare "return 1" looks like a crash. "pause" reads a
// line from stdin, so script callers can redirect stdin from NUL to continue
// immediately.
void pauseIfInteractive();
void printUsage();

// Short name for a ufbx_element_type stored in SceneNodeRecord.sourceType.
const char* elementTypeName(uint32_t type);
