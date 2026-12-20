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

#include "nzbget.h"

#include <algorithm>
#include <limits>

#include "FileSystem.h"
#include "PositionalFile.h"

#ifndef WIN32
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace disk
{

namespace
{
// WriteFile takes a 32-bit count and pwrite fails with EINVAL above INT_MAX on some systems; larger writes are split.
constexpr size_t MAX_WRITE_BYTES = size_t{1} << 30;
} // namespace

PositionalFile::~PositionalFile() { Close(); }

bool PositionalFile::FitsInFile(int64_t offset, size_t size)
{
	return offset >= 0 && static_cast<uint64_t>(size) <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - offset);
}

#ifdef WIN32

bool PositionalFile::Open(const char* filename, std::string& errmsg)
{
	Close();
	// FILE_SHARE_DELETE lets a finished file be renamed while another handle to it is still closing.
	m_handle = CreateFileW(FileSystem::UtfPathToWidePath(filename), GENERIC_WRITE,
						   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
						   FILE_ATTRIBUTE_NORMAL, nullptr);
	if (m_handle == INVALID_HANDLE_VALUE)
	{
		errno = 0; // GetLastErrorMessage reports the WinAPI error only when errno is clear
		errmsg = *FileSystem::GetLastErrorMessage();
		return false;
	}
	return true;
}

bool PositionalFile::IsOpen() const { return m_handle != INVALID_HANDLE_VALUE; }

bool PositionalFile::WriteAt(int64_t offset, const void* data, size_t size)
{
	// A synchronous handle does not promise concurrent writes; serialize the whole write so a short write cannot
	// interleave with another caller's call.
	std::lock_guard<std::mutex> lock(m_writeMutex);
	if (!IsOpen() || !FitsInFile(offset, size))
	{
		return false;
	}
	const char* cursor = static_cast<const char*>(data);
	while (size > 0)
	{
		// The handle is synchronous, so WriteFile waits for the write; OVERLAPPED only carries the offset.
		OVERLAPPED position{};
		position.Offset = static_cast<DWORD>(static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
		position.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(offset) >> 32);
		const DWORD chunk = static_cast<DWORD>(std::min(size, MAX_WRITE_BYTES));
		DWORD written = 0;
		if (!WriteFile(m_handle, cursor, chunk, &written, &position) || written == 0)
		{
			return false;
		}
		cursor += written;
		offset += written;
		size -= written;
	}
	return true;
}

bool PositionalFile::Close()
{
	if (!IsOpen())
	{
		return true;
	}
	const bool closed = CloseHandle(m_handle) != 0;
	m_handle = INVALID_HANDLE_VALUE;
	return closed;
}

#else

bool PositionalFile::Open(const char* filename, std::string& errmsg)
{
	Close();
	// O_CLOEXEC keeps the descriptor out of unpackers and scripts started while the file is open.
	m_fd = open(filename, O_WRONLY | O_CLOEXEC);
	if (m_fd < 0)
	{
		errmsg = *FileSystem::GetLastErrorMessage();
		return false;
	}
	return true;
}

bool PositionalFile::IsOpen() const { return m_fd >= 0; }

bool PositionalFile::WriteAt(int64_t offset, const void* data, size_t size)
{
	if (!IsOpen() || !FitsInFile(offset, size))
	{
		return false;
	}
	// off_t may be 32 bits; a range it cannot address would wrap into another place silently.
	const int64_t end = offset + static_cast<int64_t>(size);
	if (static_cast<int64_t>(static_cast<off_t>(end)) != end)
	{
		return false;
	}
	const char* cursor = static_cast<const char*>(data);
	while (size > 0)
	{
		const size_t chunk = std::min(size, MAX_WRITE_BYTES);
		const ssize_t written = pwrite(m_fd, cursor, chunk, static_cast<off_t>(offset));
		if (written < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			return false;
		}
		if (written == 0)
		{
			// A zero-byte write of a non-empty buffer is a full disk in practice; errno would be stale otherwise.
			errno = ENOSPC;
			return false;
		}
		cursor += written;
		offset += written;
		size -= static_cast<size_t>(written);
	}
	return true;
}

bool PositionalFile::Close()
{
	if (!IsOpen())
	{
		return true;
	}
	const bool closed = close(m_fd) == 0;
	m_fd = -1;
	return closed;
}

#endif

} // namespace disk
