/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2026 Denis <denis@nzbget.com>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef POSITIONALFILE_H
#define POSITIONALFILE_H

#include <string>
#include <mutex>

namespace disk
{

// An open file written at explicit offsets. It keeps no stream position and no buffer, so writes
// to different ranges need no seek. WriteAt may run concurrently on all platforms; on Windows a mutex
// serializes calls. Open, Close and the destructor must not overlap a WriteAt, because a closed descriptor
// may be reused by another file.
class PositionalFile
{
public:
	PositionalFile() = default;
	~PositionalFile();
	PositionalFile(const PositionalFile&) = delete;
	PositionalFile& operator=(const PositionalFile&) = delete;

	// Opens an existing file for writing. On failure returns false and sets errmsg.
	bool Open(const char* filename, std::string& errmsg);
	bool IsOpen() const;
	// Writes all of data at offset, retrying short writes. Returns false on error or when not open.
	bool WriteAt(int64_t offset, const void* data, size_t size);
	// Releases the file. False when the file was open and the system reported an error on close; it is released either way.
	bool Close();

private:
	static bool FitsInFile(int64_t offset, size_t size);
#ifdef WIN32
	HANDLE m_handle = INVALID_HANDLE_VALUE;
	std::mutex m_writeMutex;
#else
	int m_fd = -1;
#endif
};

} // namespace disk

#endif
