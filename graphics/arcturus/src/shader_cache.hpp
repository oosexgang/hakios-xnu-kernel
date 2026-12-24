// What the compiler made, as a file: a stage or a kernel written out whole and read back. compiler.cpp says which file
// is whose (the names mix in all that the words depend on) and where they are kept; here is only what is in one.
//
// A file is believed for nothing: the directory may have been open to others, and the phone may have stopped in the
// middle of a write. What does not read to its last byte, does not add up, or counts more than the driver's tables hold
// is no stage, and the function is compiled again.
#pragma once

#include <memory>
#include <string>

#include "arcturus-engine/compiler.hpp"

namespace arcturus::engine {

std::string cacheBytes(const CompiledStage& s);
std::string cacheBytes(const CompiledKernel& k);
// nullptr: not one written by the above
std::unique_ptr<CompiledStage> stageOfCache(const std::string& bytes);
std::unique_ptr<CompiledKernel> kernelOfCache(const std::string& bytes);

// The words, the immediates and the name of a Kernel are pointers into what owns it: set to this owner's, after a copy
void ownKernel(CompiledStage& s);
void ownKernel(CompiledKernel& k);

// PATH made whole or not at all (written beside it, and renamed)
bool cacheFileWrite(const std::string& path, const std::string& bytes);
// TRUSTED: a read-only seed of the system image's. A file of the writable cache is taken only when it is this user's or
// root's and no one else may write it: the directory is the process's own, but one made by an older build was open to
// all. "" when there is none to take.
std::string cacheFileRead(const std::string& path, bool trusted);

}  // namespace arcturus::engine
