/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2025-2026 Denis <denis@nzbget.com>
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

#include <format>
#include <fstream>
#include <boost/regex.hpp>
#include "Validators.h"

namespace SystemHealth
{
Validator::~Validator() = default;

Status RequiredOption(std::string_view name, std::string_view value)
{
	if (value.empty())
	{
		return Status::Error("'" + std::string(name) +
							 "' is required and cannot be empty");
	}

	return Status::Ok();
}

Status RequiredPathOption(std::string_view name, const fs::path& value)
{
	if (value.empty())
	{
		return Status::Error("'" + std::string(name) +
							 "' is required and cannot be empty");
	}

	return Status::Ok();	
}

Status UniquePath(
	std::string_view name, const fs::path& path,
	const std::vector<std::pair<std::string_view, const fs::path&>>& other)
{
	if (path.empty()) return Status::Ok();

	const auto found = std::find_if(other.cbegin(), other.cend(),
									[&](const auto& pair) { return pair.second == path; });

	if (found == other.cend()) return Status::Ok();

	return Status::Warning("'" + std::string(name) + "' and '" + std::string(found->first) +
						   "' are identical that can lead to unexpected behavior");
}

Status CheckPassword(std::string_view password)
{
	if (password.empty())
	{
		return Status::Warning("Password is set to empty");
	}

	if (password.length() < 8)
	{
		return Status::Info("Password is too short (recommended minimum 8 characters)");
	}

	return Status::Ok();
}

Status CheckPositiveNum(std::string_view name, int value)
{
	if (value < 0) return Status::Error("'" + std::string(name) + "' option must not be negative");
	return Status::Ok();
}

namespace File
{

Status Exists(const fs::path& path)
{
	fs::error_code ec;
	bool exists = fs::exists(path, ec);
	if (ec)
	{
		return Status::Error(std::format("Failed to check {}: {}", fs::u8string(path), ec.message()));
	}

	if (!exists)
	{
		return Status::Error(std::format("{} file doesn't exist", fs::u8string(path)));
	}

	bool isFile = fs::is_regular_file(path, ec);
	if (ec)
	{
		return Status::Error(std::format("Failed to check type of {}: {}", fs::u8string(path), ec.message()));
	}

	if (!isFile)
	{
		return Status::Error(std::format("{} exists but is not a regular file", fs::u8string(path)));
	}

	return Status::Ok();
}

Status Readable(const fs::path& path)
{
	std::ifstream file(path.c_str());
	if (file.is_open())
	{
		return Status::Ok();
	}

	return Status::Error(std::format("Failed to read {}: {}", fs::u8string(path), std::strerror(errno)));
}

Status Writable(const fs::path& path)
{
	std::ofstream file(path.c_str(), std::ios::app);
	if (file.is_open())
	{
		return Status::Ok();
	}

	return Status::Error(std::format("Failed to write to {}: {}", fs::u8string(path), std::strerror(errno)));
}

Status Executable(const fs::path& path)
{
#ifdef _WIN32
	if (!path.has_extension())
	{
		return Status::Error(std::format("{} is not executable: missing file extension", fs::u8string(path)));
	}

	std::string ext = fs::u8string(path.extension());
	std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
	if (ext == ".exe" || ext == ".bat" || ext == ".cmd" || ext == ".com")
	{
		return Status::Ok();
	}

	return Status::Error(std::format("{} is not executable: invalid extension ({})", fs::u8string(path), ext));

#else
	if (access(path.c_str(), X_OK) == 0)
	{
		return Status::Ok();
	}

	return Status::Error(std::format("{} is not executable: {}", fs::u8string(path), std::strerror(errno)));
#endif
}

bool NullOrConsoleDevice(const fs::path& path)
{
	if (path.empty()) return false;

#ifdef _WIN32
	std::string name = fs::u8string(path.filename());
	return strcasecmp(name.c_str(), "NUL") == 0 ||
		   strcasecmp(name.c_str(), "CON") == 0 ||
		   strcasecmp(name.c_str(), "CONOUT$") == 0;
#else
	std::string p = path.string();
	return p == "/dev/null" || p == "/dev/stdout" || p == "/dev/stderr";
#endif
}

}  // namespace File

namespace Directory
{

Status Exists(const fs::path& path)
{
	fs::error_code ec;
	bool exists = fs::exists(path, ec);
	if (ec)
	{
		return Status::Error(std::format("Failed to check {}: {}", fs::u8string(path), ec.message()));
	}

	if (!exists)
	{
		return Status::Error(std::format("{} directory does not exist", fs::u8string(path)));
	}

	bool isDir = fs::is_directory(path, ec);
	if (ec)
	{
		return Status::Error(std::format("Failed to check type of {}: {}", fs::u8string(path), ec.message()));
	}

	if (!isDir)
	{
		return Status::Error(std::format("{} is not a directory", fs::u8string(path)));
	}

	return Status::Ok();
}

Status Readable(const fs::path& path)
{
	fs::error_code ec;
	fs::directory_iterator it(path, ec);
	if (ec)
	{
		return Status::Error(std::format("Failed to read {} directory: {}", fs::u8string(path), ec.message()));
	}

	return Status::Ok();
}

Status Writable(const fs::path& path)
{
	const fs::path testPath = path / "nzbget_write_test.tmp";
	{
		std::ofstream testFile(testPath.c_str());
		if (!testFile.is_open())
		{
			return Status::Error(std::format("Failed to write to {}: {}", fs::u8string(path), std::strerror(errno)));
		}

		testFile << "Write test";
		if (testFile.fail())
		{
			testFile.close();
			std::string message =
				std::format("Failed to write content to {}: {}", fs::u8string(path), std::strerror(errno));

			fs::error_code ignore;
			fs::remove(testPath, ignore);
			return Status::Error(std::move(message));
		}
	}

	fs::error_code ec;
	fs::remove(testPath, ec);
	if (ec)
	{
		return Status::Warning(
			std::format("Writable check failed during cleanup for {}: {}", fs::u8string(path), ec.message()));
	}

	return Status::Ok();
}

}  // namespace Directory

namespace Network
{

Status ValidHost(std::string_view hostname, Connection::EIPVersion ipv)
{
	if (hostname.empty())
	{
		return Status::Error("Hostname or IP address is empty");
	}

	if (hostname.size() > 255)
	{
		return Status::Error("Hostname is too long (maximum 255 characters)");
	}

	bool hasBrackets = (hostname.size() >= 2 && hostname.front() == '[' && hostname.back() == ']');
	std::string_view ip = hasBrackets ? hostname.substr(1, hostname.size() - 2) : hostname;

	boost::system::error_code ecv4, ecv6;
	boost::asio::ip::make_address_v4(ip, ecv4);
	boost::asio::ip::make_address_v6(ip, ecv6);

	bool isV4 = !ecv4;
	bool isV6 = !ecv6;

	if (isV4 || isV6)
	{
		if (ipv == Connection::EIPVersion::ipV4 && isV6)
		{
			return Status::Error("IPv6 address '" + std::string(ip) + "' is provided, but connection mode is set to IPv4");
		}
		if (ipv == Connection::EIPVersion::ipV6 && isV4)
		{
			return Status::Error("IPv4 address '" + std::string(ip) + "' is provided, but connection mode is set to IPv6");
		}

		if (hasBrackets)
		{
			return Status::Error("Remove brackets from the IP address, e.g., '" + std::string(ip) + "'");
		}
		return Status::Ok();
	}

	static const boost::regex regex(
		R"(^([a-zA-Z0-9_]|[a-zA-Z0-9_][a-zA-Z0-9_\-]{0,61}[a-zA-Z0-9_])(\.([a-zA-Z0-9_]|[a-zA-Z0-9_][a-zA-Z0-9_\-]{0,61}[a-zA-Z0-9_]))*$)"
	);

	if (!hasBrackets && boost::regex_match(hostname.begin(), hostname.end(), regex))
	{
		return Status::Ok();
	}

	return Status::Error("Invalid hostname or IP address: '" + std::string(hostname) + "'");
}

Status ValidPort(int port)
{
	if (port < 1 || port > 65535) return Status::Error("Port must be between 1 and 65535");

	return Status::Ok();
}
}  // namespace Network
}  // namespace SystemHealth
