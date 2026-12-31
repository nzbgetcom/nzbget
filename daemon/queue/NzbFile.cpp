/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2004 Sven Henkel <sidddy@users.sourceforge.net>
 *  Copyright (C) 2007-2016 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2024-2026 Denis <denis@nzbget.com>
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
#include "NzbFile.h"
#include "Log.h"
#include "DownloadInfo.h"
#include "Options.h"
#include "DiskState.h"
#include "Util.h"
#include "FileSystem.h"
#include "Deobfuscation.h"
#include "FileTypes.h"
#include <charconv>
#include <system_error>

constexpr int MAX_SEGMENT_NUMBER = 262144;
constexpr int MAX_SEGMENT_SIZE = 8 * 1024 * 1024; // 8MiB

NzbFile::NzbFile(const char* fileName, const char* category) 
	: m_fileName{ fileName ? fileName : "" }
	, m_ignoreNextError(false)
{
	debug("Creating NZBFile");

	m_nzbInfo = std::make_unique<NzbInfo>();
	m_nzbInfo->SetFilename(fileName);
	m_nzbInfo->SetCategory(category);
	m_nzbInfo->BuildDestDirName();
}

void NzbFile::LogDebugInfo()
{
	info(" NZBFile %s", m_fileName.c_str());
}

bool NzbFile::ParseSegmentValue(const char* text, int64_t max, int64_t& value)
{
	if (!text)
	{
		return false;
	}
	int64_t parsed = 0;
	const char* end = text + strlen(text);
	if (std::from_chars(text, end, parsed).ec != std::errc() || parsed < 1 || parsed > max)
	{
		return false;
	}
	value = parsed;
	return true;
}

ArticleInfo* NzbFile::AddArticle(FileInfo* fileInfo, std::unique_ptr<ArticleInfo> articleInfo)
{
	size_t index = Util::SafeIntCast<int, size_t>(articleInfo->GetPartNumber() - 1);

	// make Article-List big enough
	if (index >= fileInfo->GetArticles()->size())
	{
		fileInfo->GetArticles()->resize(index + 1);
	}

	(*fileInfo->GetArticles())[index] = std::move(articleInfo);
	
	return (*fileInfo->GetArticles())[index].get();
}

void NzbFile::AddFileInfo(std::unique_ptr<FileInfo> fileInfo)
{
	// Compacts the article list in one pass and calculates the file size. A gap is a missed article that counts as
	// the size of the first article; every article has a valid size, so that size is never zero. A refused segment
	// takes a slot of its own, so it is missed even when its number is unknown.
	ArticleList* articles = fileInfo->GetArticles();
	const size_t declaredArticles = articles->size();
	int64 size = 0;
	int64 oneSize = 0;
	size_t kept = 0;
	for (size_t i = 0; i < articles->size(); i++)
	{
		ArticleInfo* article = (*articles)[i].get();
		if (!article)
		{
			continue;
		}
		size += article->GetSize();
		if (oneSize == 0)
		{
			oneSize = article->GetSize();
		}
		if (kept != i)
		{
			(*articles)[kept] = std::move((*articles)[i]);
		}
		kept++;
	}
	articles->erase(articles->begin() + static_cast<std::ptrdiff_t>(kept), articles->end());
	articles->shrink_to_fit();

	if (articles->empty())
	{
		return;
	}

	// A refused segment can duplicate a stored number, so the total may over-count and the file is then repaired.
	const int64 totalArticles =
		std::max(static_cast<int64>(declaredArticles), static_cast<int64>(kept) + m_refusedSegments);
	const int64 missedArticles = totalArticles - static_cast<int64>(kept);
	const int64 missedSize = missedArticles * oneSize;
	size += missedSize;
	fileInfo->SetNzbInfo(m_nzbInfo.get());
	fileInfo->SetSize(size);
	fileInfo->SetRemainingSize(size - missedSize);
	fileInfo->SetMissedSize(missedSize);
	fileInfo->SetTotalArticles(static_cast<int>(totalArticles));
	fileInfo->SetMissedArticles(static_cast<int>(missedArticles));
	m_nzbInfo->GetFileList()->Add(std::move(fileInfo));
}

bool NzbFile::HasDuplicateFilenames(const std::vector<std::string>& names)
{
	const FileList* files = m_nzbInfo->GetFileList();
	for (size_t i = 0; i < names.size(); i++)
	{
		int dupe = 1;
		for (size_t j = i + 1; j < names.size(); j++)
		{
			if (names[i] == names[j] && strcmp(files->at(i)->GetSubject(), files->at(j)->GetSubject()))
			{
				dupe++;
			}
		}

		// If more than two files have the same parsed filename but different subjects,
		// this means, that the parsing was not correct.
		// in this case we take subjects as filenames to prevent
		// false "duplicate files"-alarm.
		// It's Ok for just two files to have the same filename, this is
		// an often case by posting-errors to repost bad files
		if (dupe > 2 || (dupe == 2 && names.size() == 2))
		{
			return true;
		}
	}

	return false;
}

// Files without <subject> are named after the nzb-file and get the element id as subject
std::vector<std::string> NzbFile::ParseFilenames()
{
	FileList* files = m_nzbInfo->GetFileList();
	std::vector<std::string> names;
	std::vector<size_t> withoutSubject;
	names.reserve(files->size());
	for (size_t i = 0; i < files->size(); i++)
	{
		FileInfo* fileInfo = files->at(i).get();
		if (fileInfo->GetSubject())
		{
			names.push_back(Deobfuscation::Deobfuscate(fileInfo->GetSubject()));
			continue;
		}

		// Malformed file element without subject. We generate subject using internal element id.
		fileInfo->SetSubject(CString::FormatStr("%d", fileInfo->GetId()));
		names.push_back(m_fileName);
		withoutSubject.push_back(i);
	}

	// the id of a generated subject needs no parsing, so it is the name if the names collide
	if (!withoutSubject.empty() && HasDuplicateFilenames(names))
	{
		for (size_t i : withoutSubject)
		{
			names[i] = files->at(i)->GetSubject();
		}
	}

	return names;
}

/**
 * Generate filenames from subjects and check if the parsing of subject was correct.
 */
void NzbFile::BuildFilenames()
{
	FileList* files = m_nzbInfo->GetFileList();

	std::vector<std::string> names = ParseFilenames();
	if (HasDuplicateFilenames(names))
	{
		m_nzbInfo->SetManyDupeFiles(true);
		for (size_t i = 0; i < files->size(); i++)
		{
			const char* subject = files->at(i)->GetSubject();
			if (!Deobfuscation::IsDelimitedName(subject, names[i]))
			{
				names[i] = subject;
			}
		}
	}

	for (size_t i = 0; i < files->size(); i++)
	{
		FileInfo* fileInfo = files->at(i).get();
		detail("Filename from subject %s: %s", fileInfo->GetSubject(), names[i].c_str());
		fileInfo->SetFilename(std::move(names[i]));
	}
}

// Number of parts from the end of the subject, for example 274 from: "movie.rar" yEnc (1/274). 0 if there is none.
static int PartsFromSubject(std::string_view subject)
{
	// some programs write the size of the file after it
	size_t end = subject.find_last_not_of(" 0123456789");
	if (end == std::string_view::npos || subject[end] != ')')
	{
		return 0;
	}

	size_t start = subject.rfind('(', end);
	size_t slash = subject.rfind('/', end);
	if (start == std::string_view::npos || slash == std::string_view::npos || slash < start)
	{
		return 0;
	}

	auto number = [](std::string_view text)
	{
		int value = 0;
		auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), value);
		return error == std::errc() && last == text.data() + text.size() ? value : 0;
	};

	int part = number(subject.substr(start + 1, slash - start - 1));
	int parts = number(subject.substr(slash + 1, end - slash - 1));
	return part > 0 && part <= parts && parts <= MAX_SEGMENT_NUMBER ? parts : 0;
}

/**
 * An nzb-file can be cut off: for each file it lists only the first parts, without gaps. That can only be seen in the
 * subject, which has the number of all parts. The missing ones are counted like gaps, so the health is right from the start.
 *
 * But the number in the subject can be wrong, in obfuscated posts it is sometimes random. The size of the last listed part
 * shows it: only the real last part of a file is smaller than the others. If the number is proven wrong for one file, it is
 * not used for any file of this nzb-file, because a complete download must never be treated as damaged.
 */
void NzbFile::CountUnlistedArticles()
{
	// The sizes in the nzb-file are of encoded parts, which differ a little although they contain the same amount of data.
	auto isFullSize = [](int size, int fullSize) { return size * 100 >= fullSize * 97; };

	int largestOfAll = 0;
	for (FileInfo* fileInfo : m_nzbInfo->GetFileList())
	{
		for (ArticleInfo* article : fileInfo->GetArticles())
		{
			largestOfAll = std::max(largestOfAll, article->GetSize());
		}
	}

	std::vector<std::pair<FileInfo*, int>> truncatedFiles;
	for (FileInfo* fileInfo : m_nzbInfo->GetFileList())
	{
		const int parts = PartsFromSubject(fileInfo->GetSubject());
		const int listed = fileInfo->GetTotalArticles();
		if (parts == 0 || parts == listed)
		{
			continue;
		}

		int largest = 0;
		for (ArticleInfo* article : fileInfo->GetArticles())
		{
			largest = std::max(largest, article->GetSize());
		}
		if (fileInfo->GetArticles()->size() == 1)
		{
			largest = largestOfAll; // there is nothing to compare it with in the file itself
		}

		if (parts < listed || !isFullSize(fileInfo->GetArticles()->back()->GetSize(), largest))
		{
			return;
		}
		truncatedFiles.emplace_back(fileInfo, parts);
	}

	for (auto [fileInfo, parts] : truncatedFiles)
	{
		const int unlisted = parts - fileInfo->GetTotalArticles();
		const int64 unlistedSize = static_cast<int64>(unlisted) * fileInfo->GetArticles()->front()->GetSize();
		m_nzbInfo->AddMessage(Message::mkWarning, BString<1024>("Incomplete nzb-file, it lists only %i of %i parts of %s",
			fileInfo->GetTotalArticles(), parts, fileInfo->GetFilename()));
		fileInfo->SetTotalArticles(parts);
		fileInfo->SetMissedArticles(fileInfo->GetMissedArticles() + unlisted);
		const int64 remainingSize = fileInfo->GetRemainingSize();
		fileInfo->SetSize(fileInfo->GetSize() + unlistedSize);
		fileInfo->SetRemainingSize(remainingSize); // SetSize changes it too
		fileInfo->SetMissedSize(fileInfo->GetMissedSize() + unlistedSize);
	}
}

// Files are hashed in the order of their filenames, so the hashes do not depend on the order of files in the nzb
void NzbFile::CalcHashes()
{
	std::vector<FileInfo*> sortedFiles;
	sortedFiles.reserve(m_nzbInfo->GetFileList()->size());
	for (FileInfo* fileInfo : m_nzbInfo->GetFileList())
	{
		sortedFiles.push_back(fileInfo);
	}

	std::sort(sortedFiles.begin(), sortedFiles.end(),
		[](FileInfo* first, FileInfo* second) { return strcmp(first->GetFilename(), second->GetFilename()) > 0; });

	uint32 fullContentHash = 0;
	uint32 filteredContentHash = 0;
	int useForFilteredCount = 0;

	for (FileInfo* fileInfo : sortedFiles)
	{
		// check file extension
		bool skip = !fileInfo->GetParFile() &&
			Util::MatchFileExt(fileInfo->GetFilename(), g_Options->GetParIgnoreExt(), ",;");

		for (ArticleInfo* article: fileInfo->GetArticles())
		{
			int len = strlen(article->GetMessageId());
			fullContentHash = Util::HashBJ96(article->GetMessageId(), len, fullContentHash);
			if (!skip)
			{
				filteredContentHash = Util::HashBJ96(article->GetMessageId(), len, filteredContentHash);
				useForFilteredCount++;
			}
		}
	}

	// if filtered hash is based on less than a half of files - do not use filtered hash at all
	if (useForFilteredCount < static_cast<int>(sortedFiles.size()) / 2)
	{
		filteredContentHash = 0;
	}

	m_nzbInfo->SetFullContentHash(fullContentHash);
	m_nzbInfo->SetFilteredContentHash(filteredContentHash);
}

void NzbFile::ProcessFiles()
{
	BuildFilenames();
	CountUnlistedArticles();

	for (FileInfo* fileInfo : m_nzbInfo->GetFileList())
	{
		fileInfo->MakeValidFilename();

		bool parFile = FileTypes::ContainsPar2Ext(fileInfo->GetFilename());

		m_nzbInfo->SetFileCount(m_nzbInfo->GetFileCount() + 1);
		m_nzbInfo->SetTotalArticles(m_nzbInfo->GetTotalArticles() + fileInfo->GetTotalArticles());
		m_nzbInfo->SetFailedArticles(m_nzbInfo->GetFailedArticles() + fileInfo->GetMissedArticles());
		m_nzbInfo->SetCurrentFailedArticles(m_nzbInfo->GetCurrentFailedArticles() + fileInfo->GetMissedArticles());
		m_nzbInfo->SetSize(m_nzbInfo->GetSize() + fileInfo->GetSize());
		m_nzbInfo->SetRemainingSize(m_nzbInfo->GetRemainingSize() + fileInfo->GetRemainingSize());
		m_nzbInfo->SetFailedSize(m_nzbInfo->GetFailedSize() + fileInfo->GetMissedSize());
		m_nzbInfo->SetCurrentFailedSize(m_nzbInfo->GetFailedSize());

		fileInfo->SetParFile(parFile);
		if (parFile)
		{
			m_nzbInfo->SetParSize(m_nzbInfo->GetParSize() + fileInfo->GetSize());
			m_nzbInfo->SetParFailedSize(m_nzbInfo->GetParFailedSize() + fileInfo->GetMissedSize());
			m_nzbInfo->SetParCurrentFailedSize(m_nzbInfo->GetParFailedSize());
			m_nzbInfo->SetRemainingParCount(m_nzbInfo->GetRemainingParCount() + 1);
		}
	}

	m_nzbInfo->UpdateMinMaxTime();

	CalcHashes();

	if (g_Options->GetServerMode())
	{
		for (FileInfo* fileInfo : m_nzbInfo->GetFileList())
		{
			g_DiskState->SaveFile(fileInfo);
			fileInfo->GetArticles()->clear();
		}
	}

	if (m_password.empty())
	{
		ReadPasswordFromFilename();
	}

	m_metaName = FileSystem::SanitizePathSegment(m_metaName);
	m_metaTitle = FileSystem::SanitizePathSegment(m_metaTitle);

	if (m_metaName.empty() && !m_metaTitle.empty())
	{
		m_metaName = m_metaTitle;
	}

	// Sanitize control characters (\r, \n, \t, etc.) to prevent
	// line desynchronization in the line-based DiskState file format.
	Util::SanitizeLine(m_category);

	if (!m_metaName.empty() && m_nzbInfo)
	{
		m_nzbInfo->SetMetaName(m_metaName);
	}
}
/*
* Attempt to Read the Password from the Filename encoded in {{ Bracets }}
*/
void NzbFile::ReadPasswordFromFilename()
{
	size_t start = m_fileName.find("{{");
	if (start == std::string::npos) return;
	
	start += 2;

	size_t end = m_fileName.find("}}", start);
	if (end == std::string::npos) return;

	if (start < end)
	    m_password = m_fileName.substr(start, end - start);
}

bool NzbFile::Parse()
{
	xmlSAXHandler SAX_handler = {0};
	SAX_handler.startElement = reinterpret_cast<startElementSAXFunc>(SAX_StartElement);
	SAX_handler.endElement = reinterpret_cast<endElementSAXFunc>(SAX_EndElement);
	SAX_handler.characters = reinterpret_cast<charactersSAXFunc>(SAX_characters);
	SAX_handler.error = reinterpret_cast<errorSAXFunc>(SAX_error);
	SAX_handler.getEntity = reinterpret_cast<getEntitySAXFunc>(SAX_getEntity);

	m_ignoreNextError = false;

	int ret = xmlSAXUserParseFile(&SAX_handler, this, m_fileName.c_str());

	if (ret != 0)
	{
		m_nzbInfo->AddMessage(Message::mkError, BString<1024>(
			"Error parsing nzb-file %s", FileSystem::BaseFileName(m_fileName.c_str())));
		return false;
	}

	if (m_nzbInfo->GetFileList()->empty())
	{
		m_nzbInfo->AddMessage(Message::mkError, BString<1024>(
			"Error parsing nzb-file %s: file has no content", FileSystem::BaseFileName(m_fileName.c_str())));
		return false;
	}

	ProcessFiles();

	return true;
}

void NzbFile::Parse_StartElement(const char *name, const char **atts)
{
	BString<1024> tagAttrMessage("Malformed nzb-file, tag <%s> must have attributes", name);

	m_currentElement = name;
	m_tagContent.Clear();

	if (!strcmp("file", name))
	{
		m_fileInfo = std::make_unique<FileInfo>();
		m_fileInfo->SetFilename(m_fileName.c_str());
		m_refusedSegments = 0;

		if (!atts)
		{
			m_nzbInfo->AddMessage(Message::mkWarning, tagAttrMessage);
			return;
		}

		for (int i = 0; atts[i]; i += 2)
		{
			const char* attrname = atts[i];
			const char* attrvalue = atts[i + 1];
			if (!strcmp("subject", attrname))
			{
				m_fileInfo->SetSubject(attrvalue);
			}
			if (!strcmp("date", attrname))
			{
				m_fileInfo->SetTime(atoi(attrvalue));
			}
		}
	}
	else if (!strcmp("segment", name))
	{
		if (!m_fileInfo)
		{
			m_nzbInfo->AddMessage(Message::mkWarning, "Malformed nzb-file, tag <segment> without tag <file>");
			return;
		}

		const char* bytesText = nullptr;
		const char* numberText = nullptr;
		for (int i = 0; atts && atts[i]; i += 2)
		{
			const char* attrname = atts[i];
			const char* attrvalue = atts[i + 1];
			if (!strcmp("bytes", attrname))
			{
				bytesText = attrvalue;
			}
			if (!strcmp("number", attrname))
			{
				numberText = attrvalue;
			}
		}

		// checked before AddArticle, so a bad number never grows the article list
		int64_t partNumber = 0;
		int64_t lsize = 0;
		if (!ParseSegmentValue(numberText, MAX_SEGMENT_NUMBER, partNumber) ||
			!ParseSegmentValue(bytesText, MAX_SEGMENT_SIZE, lsize))
		{
			m_refusedSegments++;
			m_nzbInfo->AddMessage(
				Message::mkWarning,
				"Malformed nzb-file, tag <segment> has an invalid number or bytes attribute, skipping it");
			return;
		}

		std::unique_ptr<ArticleInfo> article = std::make_unique<ArticleInfo>();
		article->SetPartNumber(static_cast<int>(partNumber));
		article->SetSize(static_cast<int>(lsize));
		m_article = AddArticle(m_fileInfo.get(), std::move(article));
	}
	else if (!strcmp("meta", name))
	{
		m_hasPassword = false;
		m_hasCategory = false;
		m_hasName = false;
		m_hasTitle = false;

		if (!atts)
		{
			m_nzbInfo->AddMessage(Message::mkWarning, tagAttrMessage);
			return;
		}

		for (int i = 0; atts[i] && atts[i + 1]; i += 2)
		{
			if (!strcasecmp("type", atts[i]))
			{
				if (!strcasecmp("password", atts[i + 1])) m_hasPassword = true;
				else if (!strcasecmp("category", atts[i + 1])) m_hasCategory = true;
				else if (!strcasecmp("name", atts[i + 1])) m_hasName = true;
				else if (!strcasecmp("title", atts[i + 1])) m_hasTitle = true;
			}
		}
	}
}

void NzbFile::Parse_EndElement(const char *name)
{
	if (!strcmp("file", name))
	{
		// Close the file element, add the new file to file-list
		AddFileInfo(std::move(m_fileInfo));
		m_article = nullptr;
	}
	else if (!strcmp("group", name))
	{
		if (!m_fileInfo)
		{
			// error: bad nzb-file
			return;
		}

		m_fileInfo->GetGroups()->push_back(*m_tagContent);
		m_tagContent.Clear();
	}
	else if (!strcmp("segment", name))
	{
		if (!m_fileInfo || !m_article)
		{
			// error: bad nzb-file
			return;
		}

		// Get the #text part
		BString<1024> id("<%s>", *m_tagContent);
		m_article->SetMessageId(id);
		m_article = nullptr;
	}
	else if (!strcmp("meta", name) && m_hasPassword)
	{
		m_password = m_tagContent;
	}
	else if (!strcmp("meta", name) && m_hasCategory)
	{
		m_category = m_tagContent;
	}
	else if (!strcmp("meta", name) && m_hasName)
	{
		m_metaName = m_tagContent;
	}
	else if (!strcmp("meta", name) && m_hasTitle)
	{
		m_metaTitle = m_tagContent;
	}

	m_currentElement.clear();
}

void NzbFile::Parse_Content(const char *buf, int len)
{
	m_tagContent.Append(buf, len);
}

void NzbFile::SAX_StartElement(NzbFile* file, const char *name, const char **atts)
{
	file->Parse_StartElement(name, atts);
}

void NzbFile::SAX_EndElement(NzbFile* file, const char *name)
{
	file->Parse_EndElement(name);
}

void NzbFile::SAX_characters(NzbFile* file, const char * xmlstr, int len)
{
	if (len <= 0)
		return;

	std::string str(xmlstr, len);
	if (file->m_currentElement == "meta" && file->m_hasCategory)
	{
		// Do not break existing users' filters that rely on this normalization
		Util::Trim(str);
	}

	if (!str.empty())
	{
		file->Parse_Content(str.data(), str.length());
	}
}

void* NzbFile::SAX_getEntity(NzbFile* file, const char * name)
{
	xmlEntityPtr e = xmlGetPredefinedEntity(reinterpret_cast<const xmlChar*>(name));

	if (!e)
	{
		file->m_nzbInfo->AddMessage(Message::mkWarning, "entity not found");
		file->m_ignoreNextError = true;
	}

	return e;
}

void NzbFile::SAX_error(NzbFile* file, const char *msg, ...)
{
	if (file->m_ignoreNextError)
	{
		file->m_ignoreNextError = false;
		return;
	}

	va_list argp;
	va_start(argp, msg);
	char errMsg[1024];
	vsnprintf(errMsg, sizeof(errMsg), msg, argp);
	errMsg[1024-1] = '\0';
	va_end(argp);

	// remove trailing CRLF
	for (char* pend = errMsg + strlen(errMsg) - 1; pend >= errMsg && (*pend == '\n' || *pend == '\r' || *pend == ' '); pend--) *pend = '\0';

	file->m_nzbInfo->AddMessage(Message::mkError, BString<1024>("Error parsing nzb-file: %s", errMsg));
}
