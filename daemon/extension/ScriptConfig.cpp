/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2013-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2023 Denis <denis@nzbget.com>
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

#include "Util.h"
#include "FileSystem.h"
#include "Options.h"
#include "Log.h"
#include "ScriptConfig.h"

void ScriptConfig::InitOptions()
{
	InitConfigTemplates();
}

bool ScriptConfig::LoadConfig(Options::OptEntries* optEntries)
{
	// read config file
	DiskFile infile;

	if (!infile.Open(g_Options->GetConfigFilename(), DiskFile::omRead))
	{
		return false;
	}

	int fileLen = (int)FileSystem::FileSize(g_Options->GetConfigFilename());
	CString buf;
	buf.Reserve(fileLen);

	while (infile.ReadLine(buf, fileLen + 1))
	{
		// remove trailing '\n' and '\r' and spaces
		Util::TrimRight(buf);

		// skip comments and empty lines
		if (buf[0] == 0 || buf[0] == '#' || strspn(buf, " ") == strlen(buf))
		{
			continue;
		}

		CString optname;
		CString optvalue;
		if (Options::SplitOptionString(buf, optname, optvalue))
		{
			optEntries->emplace_back(optname, optvalue);
		}
	}

	infile.Close();

	Options::ConvertOldOptions(optEntries);

	return true;
}

namespace
{
// Writes the settings in two steps, because without them nothing works: first a complete copy next to the file, and only if
// that worked the file itself. A full disk already shows with the copy. The file is overwritten and not replaced by the copy,
// so its permissions and owner stay, and it can be a link or a single file in a container.
bool WriteConfigFile(const char* filename, const std::string& content)
{
	const std::string copy = std::string(filename) + ".new";
	const int size = static_cast<int>(content.size());

	// There are passwords in it: the copy gets the permissions of the file while it is still empty.
	// If no file can be created there, it is only the permission for the directory that is missing.
	const bool hasCopy = FileSystem::SaveBufferIntoFile(copy.c_str(), "", 0);
	if (hasCopy)
	{
		fs::error_code ec;
		const auto status = fs::status(fs::u8path(filename), ec);
		if (!ec)
		{
			fs::permissions(fs::u8path(copy), status.permissions(), ec);
		}

		if (!FileSystem::SaveBufferIntoFile(copy.c_str(), content.data(), size))
		{
			error("Could not save the settings, the old ones stay: could not write file %s: %s", copy.c_str(),
				*FileSystem::GetLastErrorMessage());
			FileSystem::DeleteFile(copy.c_str());
			return false;
		}
	}

	DiskFile file;
	bool ok = file.Open(filename, DiskFile::omReadWrite);
	if (ok)
	{
		ok = file.Write(content.data(), size) == size;
		ok = file.Close() && ok;
		ok = ok && FileSystem::TruncateFile(filename, size);
	}

	if (!ok)
	{
		error("Could not write file %s: %s%s%s", filename, *FileSystem::GetLastErrorMessage(),
			hasCopy ? ". The new settings are in " : "", hasCopy ? copy.c_str() : "");
		return false;
	}

	if (hasCopy)
	{
		FileSystem::DeleteFile(copy.c_str());
	}
	return true;
}
}

bool ScriptConfig::SaveConfig(Options::OptEntries* optEntries)
{
	struct CaseInsensitiveLess
	{
		bool operator()(std::string_view a, std::string_view b) const
		{
			return std::lexicographical_compare(
				a.begin(), a.end(), b.begin(), b.end(),
				[](unsigned char ca, unsigned char cb)
				{
					return std::tolower(ca) < std::tolower(cb);
				}
			);
		}
	};

	// save to config file
	DiskFile infile;

	if (!infile.Open(g_Options->GetConfigFilename(), DiskFile::omRead))
	{
		return false;
	}

	std::map<std::string_view, std::string_view, CaseInsensitiveLess> values;
	for (const auto& entry : *optEntries)
	{
		if (entry.GetName() && entry.GetValue())
		{
			values[entry.GetName()] = entry.GetValue();
		}
	}

	std::set<std::string_view, CaseInsensitiveLess> writtenOptions;

	// read config file into memory array
	int fileLen = (int)FileSystem::FileSize(g_Options->GetConfigFilename()) + 1;
	CString content;
	content.Reserve(fileLen);
	std::vector<CString> config;
	while (infile.ReadLine(content, fileLen + 1))
	{
		config.push_back(*content);
	}
	content.Clear();
	const bool readError = infile.Error();
	infile.Close();
	if (readError)
	{
		error("Could not read file %s", g_Options->GetConfigFilename());
		return false;
	}

	// replace old values of existing options with new values
	std::string text;
	const auto addOption = [&text](std::string_view name, std::string_view value)
	{
		text.append(name).append("=").append(value).append("\n");
	};
	for (CString& buf : config)
	{
		const char* eq = strchr(buf, '=');
		if (eq && buf[0] != '#')
		{
			// remove trailing '\n' and '\r' and spaces
			buf.TrimRight();

			CString optname;
			CString optvalue;
			if (g_Options->SplitOptionString(buf, optname, optvalue))
			{
				auto it = values.find(*optname);
				if (it != values.end() && writtenOptions.insert(it->first).second)
				{
					addOption(it->first, it->second);
				}
			}
		}
		else
		{
			text.append(*buf);
		}
	}

	// The last line can be without a line break. The first new option would become a part of it.
	if (!text.empty() && text.back() != '\n')
	{
		text += '\n';
	}

	// write new options
	for (const auto& entry : *optEntries)
	{
		if (entry.GetName() && entry.GetValue())
		{
			const char* name = entry.GetName();
			if (writtenOptions.insert(name).second)
			{
				auto it = values.find(name);
				std::string_view val = (it != values.end()) ? it->second : entry.GetValue();
				addOption(name, val);
			}
		}
	}

	return WriteConfigFile(g_Options->GetConfigFilename(), text);
}

bool ScriptConfig::LoadConfigTemplates(ConfigTemplates* configTemplates)
{
	CharBuffer buffer;
	if (!FileSystem::LoadFileIntoBuffer(g_Options->GetConfigTemplate(), buffer, true))
	{
		return false;
	}
	configTemplates->emplace_back(ConfigTemplate(buffer));

	return true;
}

void ScriptConfig::InitConfigTemplates()
{
	if (!LoadConfigTemplates(&m_configTemplates))
	{
		error("Could not read configuration templates");
	}
}
