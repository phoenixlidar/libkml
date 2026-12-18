// Copyright 2009, Google Inc. All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
//  1. Redistributions of source code must retain the above copyright notice,
//     this list of conditions and the following disclaimer.
//  2. Redistributions in binary form must reproduce the above copyright notice,
//     this list of conditions and the following disclaimer in the documentation
//     and/or other materials provided with the distribution.
//  3. Neither the name of Google Inc. nor the names of its contributors may be
//     used to endorse or promote products derived from this software without
//     specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
// WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO
// EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
// OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
// WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
// OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
// ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// This file contains the implementation of the ZipFile class.

#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include "kml2/base/zip_file.h"
#include "kml2/base/file.h"

// AddEntry passes zlib's Z_DEFLATED and Z_DEFAULT_COMPRESSION to minizip.
// minizip-ng's mz_compat.h does not include zlib.h, so include it directly.
#include <zlib.h>

// zlib's contrib minizip and minizip-ng both provide these: minizip-ng's are
// shims around its mz_compat.h compatibility layer.
#include <unzip.h>
#include <zip.h>

namespace kmlbase {
inline namespace v2 {

// The maximum uncompressed file size we permit the underlying zip reader
// to attempt to handle by default. GetEntry reads an entry with a single
// unzReadCurrentFile call, which returns the byte count as int, so 2 GB - 1 is
// the most one call can report.
static const unsigned long kMaxUncompressedZipSize =
    static_cast<unsigned long>(std::numeric_limits<int>::max());

namespace {

// A read-only zip archive in memory, handed to minizip through its custom IO
// callbacks (zlib_filefunc64_def) so unzOpen2_64 can read a KMZ that is
// already in a string. The bytes are borrowed, so the string must outlive the
// unzFile opened on them. Invariant: position <= size.
//
// The callbacks below spell their parameters as void* and unsigned long rather
// than zlib's voidpf and uLong: minizip-ng's mz_compat.h declares the callback
// types with the plain types and does not provide the zlib typedefs, which zlib
// defines as exactly these types.
struct MemoryZipStream {
  const char* data;
  uint64_t size;
  uint64_t position;
};

// minizip calls this from unzOpen2_64 with the path given there, which is
// unused because the archive is already in memory: the stream is the
// MemoryZipStream passed as opaque. Only reading is supported.
void* ZCALLBACK MemoryZipOpen(void* opaque, const void* /*filename*/,
                              int mode) {
  if ((mode & ZLIB_FILEFUNC_MODE_READWRITEFILTER) != ZLIB_FILEFUNC_MODE_READ) {
    return nullptr;
  }
  return opaque;
}

// Copies up to size bytes from the current position and returns how many were
// copied, which is fewer than size only at the end of the archive.
unsigned long ZCALLBACK MemoryZipRead(void* /*opaque*/, void* stream,
                                      void* buf, unsigned long size) {
  MemoryZipStream* const memory = static_cast<MemoryZipStream*>(stream);
  const uint64_t available = memory->size - memory->position;
  const unsigned long count =
      available < size ? static_cast<unsigned long>(available) : size;
  std::memcpy(buf, memory->data + memory->position, count);
  memory->position += count;
  return count;
}

// The archive is read-only, so writing always fails by writing nothing.
unsigned long ZCALLBACK MemoryZipWrite(void* /*opaque*/, void* /*stream*/,
                                       const void* /*buf*/,
                                       unsigned long /*size*/) {
  return 0;
}

ZPOS64_T ZCALLBACK MemoryZipTell(void* /*opaque*/, void* stream) {
  return static_cast<MemoryZipStream*>(stream)->position;
}

// Moves the position and returns 0, or returns -1 and leaves the position
// unchanged if the origin is unknown or the target lies outside the archive.
// For SEEK_CUR and SEEK_END the offset is read as signed: zlib's minizip only
// passes small non-negative offsets there, while minizip-ng forwards its
// int64_t offset through this unsigned parameter, so a negative delta arrives
// as its two's-complement value.
long ZCALLBACK MemoryZipSeek(void* /*opaque*/, void* stream,
                             ZPOS64_T offset, int origin) {
  MemoryZipStream* const memory = static_cast<MemoryZipStream*>(stream);
  if (origin == ZLIB_FILEFUNC_SEEK_SET) {
    if (offset > memory->size) {
      return -1;
    }
    memory->position = offset;
    return 0;
  }
  uint64_t base = 0;
  if (origin == ZLIB_FILEFUNC_SEEK_CUR) {
    base = memory->position;
  } else if (origin == ZLIB_FILEFUNC_SEEK_END) {
    base = memory->size;
  } else {
    return -1;
  }
  if (static_cast<int64_t>(offset) < 0) {
    // Unsigned negation gives the magnitude without the signed overflow that
    // negating INT64_MIN would be.
    const uint64_t backwards = 0 - offset;
    if (backwards > base) {
      return -1;
    }
    memory->position = base - backwards;
  } else {
    if (offset > memory->size - base) {
      return -1;
    }
    memory->position = base + offset;
  }
  return 0;
}

// The stream belongs to the caller of OpenMemoryZip, so there is nothing to
// release here.
int ZCALLBACK MemoryZipClose(void* /*opaque*/, void* /*stream*/) {
  return 0;
}

// Reads from memory cannot fail after the bounds checks above.
int ZCALLBACK MemoryZipError(void* /*opaque*/, void* /*stream*/) {
  return 0;
}

// Opens the zip archive held in memory for reading with minizip. Returns
// nullptr if minizip cannot parse it. The returned unzFile reads through
// memory, so memory and the bytes it points at must outlive it; close it with
// unzClose.
unzFile OpenMemoryZip(MemoryZipStream* memory) {
  zlib_filefunc64_def callbacks;
  callbacks.zopen64_file = MemoryZipOpen;
  callbacks.zread_file = MemoryZipRead;
  callbacks.zwrite_file = MemoryZipWrite;
  callbacks.ztell64_file = MemoryZipTell;
  callbacks.zseek64_file = MemoryZipSeek;
  callbacks.zclose_file = MemoryZipClose;
  callbacks.zerror_file = MemoryZipError;
  callbacks.opaque = memory;
  // Both minizips hand this path to MemoryZipOpen, which ignores it. It only
  // needs to be non-null.
  return unzOpen2_64("", &callbacks);
}

}  // namespace

// This class hides the use of minizip from the interface.
class MinizipFile {
 public:
  MinizipFile(zipFile zipfile) : zipfile_(zipfile) {}
  ~MinizipFile() {
    if (zipfile_) {
      zipClose(zipfile_, 0);
    }
  }
  zipFile get_zipfile() { return zipfile_; }
 private:
  zipFile zipfile_;
  MinizipFile(const MinizipFile&) = delete;
  MinizipFile& operator=(const MinizipFile&) = delete;
};

// Static.
ZipFile* ZipFile::OpenFromString(const string& zip_data) {
  return IsZipData(zip_data) ? new ZipFile(zip_data) : nullptr;
}

// Static.
ZipFile* ZipFile::OpenFromFile(const char* file_path) {
  if (!File::Exists(file_path)) {
    return nullptr;
  }
  string data;
  if (!File::ReadFileToString(file_path, &data)) {
    return nullptr;
  }
  return OpenFromString(data);
}

// Static.
ZipFile* ZipFile::Create(const char* file_path) {
  zipFile zipfile = zipOpen(file_path, 0);
  if (!zipfile) {
    return nullptr;
  }
  MinizipFile* minizipfile = new MinizipFile(zipfile);
  if (!minizipfile) {
    return nullptr;
  }
  return new ZipFile(minizipfile);
}

// Private. Class constructed with static methods.
ZipFile::ZipFile(const string& data)
  : minizip_file_(nullptr), data_(data),
    max_uncompressed_file_size_(kMaxUncompressedZipSize) {
  // Fill the table of contents for this zipfile.
  MemoryZipStream memory = {data.data(), data.size(), 0};
  unzFile zfile = OpenMemoryZip(&memory);
  if (zfile) {
    unz_file_info64 finfo;
    do {
      static char buf[1024];
      if (unzGetCurrentFileInfo64(zfile, &finfo, buf, sizeof(buf),
                                  nullptr, 0, nullptr, 0) == UNZ_OK) {
        zipfile_toc_.push_back(buf);
      }
    } while (unzGoToNextFile(zfile) == UNZ_OK);
    unzClose(zfile);
  }
}

// Private. Class constructed with static methods.
ZipFile::ZipFile(MinizipFile* minizip_file)
  : minizip_file_(minizip_file),
    max_uncompressed_file_size_(kMaxUncompressedZipSize) {}

ZipFile::~ZipFile() {
  // unique_ptr takes care of minizip_file_.
}

// Static.
bool ZipFile::IsZipData(const string& zip_data) {
  return zip_data.substr(0, 4) == "PK\003\004" ? true : false;
}

bool ZipFile::FindFirstOf(const string& file_extension,
                          string* path_in_zip) const {
  if (!path_in_zip) {
    return false;
  }
  kmlbase::StringVector::const_iterator itr = zipfile_toc_.begin();
  for(; itr != zipfile_toc_.end(); ++itr) {
    if (kmlbase::StringEndsWith(*itr, file_extension)) {
      *path_in_zip = *itr;
      return true;
    }
  }
  return false;
}

bool ZipFile::GetToc(kmlbase::StringVector* subfiles) const {
  if (!subfiles) {
    return false;
  }
  *subfiles = zipfile_toc_;
  return true;
}

// Is the requested path in the Zip file's table of contents?
bool ZipFile::IsInToc(const string& path_in_zip) const {
  kmlbase::StringVector::const_iterator itr = zipfile_toc_.begin();
  for(; itr != zipfile_toc_.end(); ++itr) {
    if (*itr == path_in_zip) {
      return true;
    }
  }
  return false;
}

// This helper class owns the closing of the unzFile handle used in the
// GetEntry method.
class UnzFileHelper {
 public:
  UnzFileHelper(unzFile unzfile) : unzfile_(unzfile) {}
  ~UnzFileHelper() { unzClose(unzfile_); }
  unzFile get_unzfile() { return unzfile_; }
 private:
  unzFile unzfile_;
};

bool ZipFile::GetEntry(const string& path_in_zip,
                       string* output) const {
  // Check the TOC first.
  if (!IsInToc(path_in_zip)) {
    return false;
  }
  // memory must outlive unzfilehelper, which reads through it until it closes
  // the unzFile, so it is declared first.
  MemoryZipStream memory = {data_.data(), data_.size(), 0};
  unzFile unzfile = OpenMemoryZip(&memory);
  if (!unzfile) {
    return false;
  }

  std::unique_ptr<UnzFileHelper> unzfilehelper(new UnzFileHelper(unzfile));
  unz_file_info64 finfo;
  // The third argument 0 selects the library's default name comparison. In
  // minizip-ng's compat layer that parameter is a case flag or, from
  // MZ_COMPAT_VERSION 110, a comparer pointer whose values 0 to 2 are read as
  // the same case flags, so 0 means the default in every variant.
  if (unzLocateFile(unzfilehelper->get_unzfile(),
                    path_in_zip.c_str(), 0) != UNZ_OK ||
      unzOpenCurrentFile(unzfilehelper->get_unzfile()) != UNZ_OK ||
      unzGetCurrentFileInfo64(unzfilehelper->get_unzfile(), &finfo, nullptr, 0,
                              nullptr, 0, nullptr, 0) != UNZ_OK) {
    return false;
  }
  if (finfo.uncompressed_size == 0 ||
      finfo.uncompressed_size > max_uncompressed_file_size_) {
    // Refuse the entry before allocating a buffer for it. The size comes from
    // the archive, so a corrupt header can claim anything: bad-too-large.kmz
    // in the tests claims 4294967294 bytes. An empty entry is refused too.
    return false;
  }
  // We permit output to be nullptr.
  if (!output) {
    return true;
  }
  // set_max_uncompressed_file_size accepts limits above what one
  // unzReadCurrentFile call can report in its int result, so an entry that
  // large cannot be read whatever the limit says.
  if (finfo.uncompressed_size > kMaxUncompressedZipSize) {
    return false;
  }
  const unsigned int nbytes =
      static_cast<unsigned int>(finfo.uncompressed_size);
  char* filedata = new char[nbytes];
  if (unzReadCurrentFile(unzfilehelper->get_unzfile(), filedata,
                         nbytes) == static_cast<int>(nbytes)) {
    output->assign(filedata, nbytes);
    delete [] filedata;
    return true;
  }
  delete [] filedata;
  return false;
}

bool ZipFile::AddEntry(const string& data,
                       const string& path_in_zip) {
  // The path must be relative to and below the archive.
  if (path_in_zip.substr(0, 1).find_first_of("/\\") != string::npos ||
      path_in_zip.substr(0, 2) == "..") {
    return false;
  }
  if (!minizip_file_) {
    return false;
  }
  zipFile zipfile = minizip_file_->get_zipfile();
  if (!zipfile) {
    return false;
  }
  zipOpenNewFileInZip(zipfile, path_in_zip.c_str(), 0, 0, 0, 0, 0, 0,
                      Z_DEFLATED, Z_DEFAULT_COMPRESSION);
  zipWriteInFileInZip(zipfile, static_cast<const void*>(data.data()),
                      static_cast<unsigned int>(data.size()));
  return zipCloseFileInZip(zipfile) == ZIP_OK;
}

}  // end inline namespace v2
}  // end namespace kmlbase
