/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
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
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */


#include "nzbget.h"

#include <boost/regex.hpp>

#include "Deobfuscation.h"
#include "FileTypes.h"
#include "FileSystem.h"

namespace
{
	constexpr size_t MAX_TITLE_LEN = 32;
	constexpr size_t MAX_PLAUSIBLE_EXT_LEN = 4;
	constexpr size_t MIN_DEOBFUSCATE_SIZE = 3;
	constexpr size_t RE_PREFIX_LEN = 4;
	constexpr size_t MIN_MIXED_ALNUM_HASH_LEN = 10;
	constexpr size_t MIN_ALNUM_HASH_LEN = 12;
	constexpr size_t MIN_CAPS_HASH_LEN = 8;
	constexpr size_t MIN_VOWELLESS_HASH_LEN = 8;
	constexpr size_t MIN_LOW_VOWEL_HASH_LEN = 24;
	constexpr size_t MIN_VOWEL_RATIO_DIVISOR = 5;
	constexpr size_t MAX_MOVIE_TITLE_LEN = 15;
	constexpr size_t MIN_NUMERIC_HASH_LEN = 16;
	constexpr size_t MIN_INTERIOR_CAPS_COUNT = 2;
	constexpr size_t MAX_SEARCH_SUBJECT_LEN = 1024; // bounds the work of the filename search (FindFilename)
	constexpr size_t MIN_CASE_TRANSITIONS_FOR_HASH = 3;
	constexpr size_t MIN_ALNUM_ALTERNATIONS_FOR_HASH = 6;

	static const boost::regex TOKEN_SPLIT_REGEX{ R"([^._\- \[\]()]+)" };
	static const boost::regex EXCLUDED_MULTIPART_REGEX{ 
		R"((part\d+\.(rar|par2)$)|(vol\d+\+\d+\.par2$))", boost::regex::icase 
	};
	// The filename search below (FindFilename) used to be the regular expression
	//
	//   (?:^|[/D])( N+ (?: \[T*\] N* )* \.(?:[A-Za-z0-9]+(?=")|[A-Za-z0-9]{2,4}(?=$|\]|[ -]*(?:yEnc|\())) )
	//
	// with D = control characters and !"#$%&*:;<=>?@[\]^`{|}~, N = any byte but '/' and D, T = any byte but D.
	// libstdc++ runs std::regex as a recursive backtracking matcher that uses stack space for every character
	// it consumes. Worker threads of the static musl (Linux, Docker/Alpine) builds have a 128 KiB stack, so a
	// subject of a few hundred characters crashed the whole daemon while an NZB was being added.
	// The functions below implement the same match with plain loops and no recursion.

	// Ends a filename: control characters and ASCII punctuation that filenames in subjects do not contain.
	// Bytes of UTF-8 sequences (0x80 and up) are not delimiters, so non-ASCII names stay whole.
	bool IsFilenameDelimiter(unsigned char ch)
	{
		if (ch < 0x20 || ch == 0x7F)
		{
			return true;
		}
		constexpr std::string_view DELIMITERS = "!\"#$%&*:;<=>?@[\\]^`{|}~";
		return DELIMITERS.find(static_cast<char>(ch)) != std::string_view::npos;
	}

	// A character of the name itself ('/' separates path parts, so it is allowed only inside [tags]).
	bool IsFilenameChar(unsigned char ch) { return ch != '/' && !IsFilenameDelimiter(ch); }

	// A character inside a [tag]; '/' is allowed there, e.g. "[01/20]".
	bool IsTagChar(unsigned char ch) { return !IsFilenameDelimiter(ch); }

	// Extensions use ASCII letters and digits only, whatever the locale says.
	bool IsExtensionChar(unsigned char ch)
	{
		return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
	}

	// Checks for an extension at subject[dot] == '.' and returns where it ends, or npos if there is none.
	// Two forms are accepted, the first one is tried first (as the alternation in the regex did):
	//  1. any number of extension characters closed by a quote: Name.longextension"
	//  2. 2 to 4 extension characters at the end of the subject, before ']', or before optional spaces and
	//     dashes followed by "yEnc" or '(' - the places where subjects end a filename. The longest of
	//     4, 3 and 2 characters that fits is taken.
	size_t MatchExtension(std::string_view subject, size_t dot)
	{
		size_t runEnd = dot + 1;
		while (runEnd < subject.size() && IsExtensionChar(subject[runEnd]))
		{
			++runEnd;
		}
		const size_t runLen = runEnd - dot - 1;

		// Form 1: only the whole run can be followed by the quote, a shorter part is followed by another
		// extension character.
		if (runLen >= 1 && runEnd < subject.size() && subject[runEnd] == '"')
		{
			return runEnd;
		}

		// Form 2
		for (size_t len = std::min<size_t>(runLen, 4); len >= 2; --len)
		{
			const size_t end = dot + 1 + len;
			if (end == subject.size() || subject[end] == ']')
			{
				return end;
			}

			// [ -]* is greedy and neither ' ' nor '-' starts "yEnc" or "(", so skipping all of them is the only
			// way the marker can follow.
			size_t marker = end;
			while (marker < subject.size() && (subject[marker] == ' ' || subject[marker] == '-'))
			{
				++marker;
			}
			if (subject.substr(marker).starts_with("yEnc") || subject.substr(marker).starts_with("("))
			{
				return end;
			}
		}

		return std::string_view::npos;
	}

	// Looks for a filename that starts at subject[start]: one or more name characters, then any number of
	// [tags] each followed by name characters, then an extension (see MatchExtension). Like the greedy regex,
	// the latest possible extension wins, so "a.b.mkv yEnc" gives "a.b.mkv" and not "a.b".
	// Returns the end of the filename, or npos if none starts here.
	size_t MatchFilenameAt(std::string_view subject, size_t start)
	{
		if (start >= subject.size() || !IsFilenameChar(subject[start]))
		{
			return std::string_view::npos;
		}

		// Collect every position where the part before the extension may end: after any name character, and
		// right after the closing bracket of a tag. Positions inside a tag are not possible ends.
		std::vector<size_t> ends;
		size_t pos = start;
		for (;;)
		{
			while (pos < subject.size() && IsFilenameChar(subject[pos]))
			{
				ends.push_back(++pos);
			}

			if (pos >= subject.size() || subject[pos] != '[')
			{
				break;
			}

			size_t close = pos + 1;
			while (close < subject.size() && IsTagChar(subject[close]))
			{
				++close;
			}
			if (close >= subject.size() || subject[close] != ']')
			{
				break; // an unclosed tag cannot be part of the name
			}

			pos = close + 1;
			ends.push_back(pos);
		}

		// The regex backtracked from the longest prefix to the shortest, so the latest end is tried first.
		for (auto it = ends.rbegin(); it != ends.rend(); ++it)
		{
			const size_t dot = *it;
			if (dot < subject.size() && subject[dot] == '.')
			{
				const size_t end = MatchExtension(subject, dot);
				if (end != std::string_view::npos)
				{
					return end;
				}
			}
		}

		return std::string_view::npos;
	}
	static const std::array<boost::regex, 11> HASHED_RELEASES_REGEXES{
		boost::regex{ "^[0-9a-zA-Z]{24,}" },
		boost::regex{ "^[a-z0-9]{16,256}$" },
		boost::regex{ "^[0-9]{16,}$" },
		boost::regex{ "^abc$", boost::regex::icase },
		boost::regex{ "^abc[-_. ]xyz", boost::regex::icase },
		boost::regex{ "^123$" },
		boost::regex{ "^b00bs$", boost::regex::icase },
		boost::regex{ "^Backup_[0-9]{5,256}S[0-9]{2}-[0-9]{2}$" },
		boost::regex{ "^[0-9]{6}_[0-9]{2}$" },
		boost::regex{ "^[A-Z]{11}[0-9]{3}$" },
		boost::regex{ "^[a-z]{12}[0-9]{3}$" },
	};

	std::string_view StripOneExtension(std::string_view str)
	{
		size_t dot = str.rfind('.');
		if (dot == std::string_view::npos) return str;
		std::string_view ext = str.substr(dot + 1);
		if (ext.empty() || ext.size() > MAX_PLAUSIBLE_EXT_LEN) return str;
		if (!std::any_of(ext.begin(), ext.end(),
			[](unsigned char c) { return std::isalpha(c); })) return str;
		return str.substr(0, dot);
	}

	struct ExtensionInfo
	{
		std::string raw;
		std::string real;
	};

	ExtensionInfo GetExtensionInfo(std::string_view str)
	{
		ExtensionInfo info;
		info.raw = FileSystem::GetFileExtension(str).value_or("");
		if (info.raw.empty())
		{
			return info;
		}

		info.real = info.raw;
		if (info.raw.size() > 1 && info.raw[0] == '.' &&
			std::all_of(info.raw.begin() + 1, info.raw.end(),
				[](unsigned char c) { return std::isdigit(c); }))
		{
			std::string_view before = str.substr(0, str.size() - info.raw.size());
			info.real = FileSystem::GetFileExtension(before).value_or("");
		}

		return info;
	}

	constexpr bool IsVowel(char c)
	{
		return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y' ||
			c == 'A' || c == 'E' || c == 'I' || c == 'O' || c == 'U' || c == 'Y';
	}

	size_t CountVowels(std::string_view str)
	{
		return static_cast<size_t>(std::count_if(str.begin(), str.end(), IsVowel));
	}

	bool LooksLikeCamelCaseTitle(std::string_view tok)
	{
		if (tok.empty()) return false;
		// All-uppercase strings are handled by all-caps heuristics, not CamelCase
		if (std::all_of(tok.begin(), tok.end(), [](char c) { return std::isupper(static_cast<unsigned char>(c)); }))
		{
			return false;
		}

		static constexpr std::string_view LAST_CENTURY = "19";	// 1900s release year prefix
		static constexpr std::string_view CURRENT_CENTURY = "20"; // 2000s release year prefix
		static constexpr std::string_view CONNECTORS[] = {
			"On", "In", "To", "Of", "At", "By", "No"
		};
		static constexpr std::string_view ROMAN_NUMERALS[] = {
			"XXX", "XXIII", "XXII", "XXI", "XX",
			"XIX", "XVIII", "XVII", "XVI", "XV", "XIV", "XIII", "XII", "XI", "X",
			"IX", "VIII", "VII", "VI", "V", "IV", "III", "II", "I"
		};

		auto isYearFn = [](std::string_view s)
		{
			return s.size() == 4 && (s.starts_with(LAST_CENTURY) || s.starts_with(CURRENT_CENTURY));
		};

		auto matchWordFn = [&](size_t p) -> size_t
		{
			if (p >= tok.size() || !std::isupper(static_cast<unsigned char>(tok[p])))
				return std::string_view::npos;

			// Check 2-letter title prepositions ("On", "In", "To", etc.)
			for (std::string_view conn : CONNECTORS)
			{
				if (tok.substr(p).starts_with(conn))
				{
					// If followed by lowercase, it belongs to a longer word (e.g. "Into", "Only")
					if (p + 2 < tok.size() && std::islower(static_cast<unsigned char>(tok[p + 2])))
						break;
					return p + 2;
				}
			}

			// Standard title word: 1 uppercase followed by at least 2 lowercase letters
			size_t end = p + 1;
			while (end < tok.size() && std::islower(static_cast<unsigned char>(tok[end])))
				++end;

			return (end - p >= 3) ? end : std::string_view::npos;
		};

		auto matchSegmentFn = [&](size_t p) -> size_t
		{
			size_t wordEnd = matchWordFn(p);
			if (wordEnd != std::string_view::npos) return wordEnd;

			// Check 2-3 uppercase letter acronyms (e.g. "OS", "HD", "TV")
			if (p + 1 < tok.size() &&
				std::isupper(static_cast<unsigned char>(tok[p])) &&
				std::isupper(static_cast<unsigned char>(tok[p + 1])))
			{
				size_t end = p + 2;
				if (end < tok.size() && std::isupper(static_cast<unsigned char>(tok[end])))
				{
					// If 4th letter is lowercase, the 3rd letter belongs to next word (e.g. "macOSVentura")
					if (end + 1 < tok.size() && std::islower(static_cast<unsigned char>(tok[end + 1])))
					{
						return end;
					}
					++end;
				}
				if (end == tok.size() ||
					std::isdigit(static_cast<unsigned char>(tok[end])) ||
					(end < tok.size() && std::isupper(static_cast<unsigned char>(tok[end]))))
				{
					return end;
				}
			}
			return std::string_view::npos;
		};

		constexpr size_t MAX_PRODUCT_PREFIX_LEN = 3;
		constexpr std::string_view RES_1080P = "1080p";
		constexpr std::string_view RES_720P = "720p";
		constexpr std::string_view RES_2160P = "2160p";
		constexpr std::string_view RES_480P = "480p";

		size_t pos = 0;
		if (tok.starts_with(RES_1080P)) pos = RES_1080P.size();
		else if (tok.starts_with(RES_2160P)) pos = RES_2160P.size();
		else if (tok.starts_with(RES_720P)) pos = RES_720P.size();
		else if (tok.starts_with(RES_480P)) pos = RES_480P.size();
		else if (std::islower(static_cast<unsigned char>(tok[0])))
		{
			// Allow short lowerCamelCase product prefixes (e.g. "i" in "iPhone", "e" in "eBay", "mac" in "macOS")
			size_t prefixEnd = 0;
			while (prefixEnd < tok.size() && std::islower(static_cast<unsigned char>(tok[prefixEnd])))
			{
				++prefixEnd;
			}
			if (prefixEnd >= 1 && prefixEnd <= MAX_PRODUCT_PREFIX_LEN &&
				(prefixEnd == 1 || CountVowels(tok.substr(0, prefixEnd)) > 0))
			{
				pos = prefixEnd;
			}
		}

		// Title must start with a capitalized word, preposition, or acronym
		pos = matchSegmentFn(pos);
		if (pos == std::string_view::npos) return false;

		// Consume intermediate segments: optional digits followed by a title word or acronym
		while (pos < tok.size())
		{
			size_t next = pos;
			while (next < tok.size() && std::isdigit(static_cast<unsigned char>(tok[next])))
				++next;

			size_t digitCount = next - pos;
			if (digitCount > 0)
			{
				std::string_view digits = tok.substr(pos, digitCount);
				// Only 1-2 digits or 4-digit release years allowed between words
				if (!isYearFn(digits) && digitCount > 2)
					break;
			}

			size_t wordEnd = matchSegmentFn(next);
			if (wordEnd == std::string_view::npos)
				break;
			pos = wordEnd;
		}

		if (pos == tok.size()) return true;

		// Check optional suffix: 1-3 digits (sequel number), 4-digit release year, 2-3 uppercase acronym, or Roman numeral
		std::string_view tail = tok.substr(pos);
		bool isNumeric = std::all_of(tail.begin(), tail.end(),
			[](char c) { return std::isdigit(static_cast<unsigned char>(c)); });

		if (isNumeric)
		{
			if (tail.size() >= 1 && tail.size() <= 3)
				return true;
			if (isYearFn(tail))
				return true;
		}

		for (std::string_view roman : ROMAN_NUMERALS)
		{
			if (tail == roman) return true;
		}

		constexpr size_t MIN_ACRONYM_SUFFIX_LEN = 2;
		constexpr size_t MAX_ACRONYM_SUFFIX_LEN = 3;
		if (tail.size() >= MIN_ACRONYM_SUFFIX_LEN && tail.size() <= MAX_ACRONYM_SUFFIX_LEN &&
			std::all_of(tail.begin(), tail.end(), [](char c) { return std::isupper(static_cast<unsigned char>(c)); }))
		{
			return true;
		}

		return false;
	}

	bool LooksLikeHashBlob(std::string_view tok)
	{
		if (tok.empty()) return true;
		// Whitelist human-readable CamelCase titles before applying hash heuristics
		if (LooksLikeCamelCaseTitle(tok)) return false;

		size_t alpha = 0, digits = 0, uppers = 0, lowers = 0;
		for (char c : tok)
		{
			auto uc = static_cast<unsigned char>(c);
			if (std::isalpha(uc))
			{
				++alpha;
				if (std::isupper(uc)) ++uppers; else ++lowers;
			}
			if (std::isdigit(uc)) ++digits;
		}

		// 1. Mixed-case alphanumeric token of 10+ chars without CamelCase
		// or 8+ chars if starting with lowercase directly followed by uppercase
		// or single-case alphanumeric token of 12+ chars
		if (alpha > 0 && digits > 0 && alpha + digits == tok.size())
		{
			bool isLowerUpperAlnumHash = (tok.size() >= MIN_CAPS_HASH_LEN &&
				std::islower(static_cast<unsigned char>(tok[0])) &&
				std::isupper(static_cast<unsigned char>(tok[1])) &&
				uppers >= MIN_INTERIOR_CAPS_COUNT);
			if (isLowerUpperAlnumHash)
			{
				return true;
			}

			bool isMixedCase = (lowers > 0 && uppers > 0);
			size_t minLen = isMixedCase ? MIN_MIXED_ALNUM_HASH_LEN : MIN_ALNUM_HASH_LEN;
			if (tok.size() >= minLen)
			{
				return true;
			}
		}

		// 2. Alphanumeric token of 8+ chars with high alpha-digit alternation (e.g. a4f9c2e1b8, k3m9p2x7q1)
		// Distinguishes random alternating hashes from real tags/brands (hevc10bit, x264bluray, x264Hi10P, S01E01E02 have <= 5 transitions)
		if (tok.size() >= MIN_MIXED_ALNUM_HASH_LEN && alpha > 0 && digits > 0 && alpha + digits == tok.size())
		{
			size_t transitions = 0;
			for (size_t i = 1; i < tok.size(); ++i)
			{
				bool prevDigit = std::isdigit(static_cast<unsigned char>(tok[i - 1]));
				bool currDigit = std::isdigit(static_cast<unsigned char>(tok[i]));
				if (prevDigit != currDigit)
				{
					++transitions;
				}
			}
			if (transitions >= MIN_ALNUM_ALTERNATIONS_FOR_HASH)
			{
				return true;
			}
		}

		// 3. Numeric ID / hash token of 16+ digits (e.g. 18446744073709551615)
		if (digits >= MIN_NUMERIC_HASH_LEN && digits == tok.size()) return true;

		// 4. Whitelist short all-caps movie/show titles up to 15 chars with plausible vowels (e.g. INTERSTELLAR, OPPENHEIMER)
		if (tok.size() <= MAX_MOVIE_TITLE_LEN && alpha > 0 && digits == 0 && uppers == alpha)
		{
			// Allow short acronyms <= 3 chars (e.g. "TV", "DL", "HDR") or words with >= 20% vowels
			if (tok.size() <= 3 || CountVowels(tok) * 5 >= tok.size())
				return false;
		}

		// 5. Random interior-caps hash with 3+ uppercase letters inside (e.g. MQHeRbSCIoPs, xKRTvErc, aBcDeFgH)
		size_t interiorAllowed = MIN_INTERIOR_CAPS_COUNT + (std::isupper(static_cast<unsigned char>(tok.front())) ? 1 : 0);
		if (tok.size() >= MIN_CAPS_HASH_LEN && digits == 0 && uppers >= interiorAllowed)
		{
			if (uppers == alpha)
			{
				if (CountVowels(tok) == 0) return true;
			}
			else
			{
				size_t caseTransitions = 0;
				for (size_t i = 1; i < tok.size(); ++i)
				{
					bool prevUpper = std::isupper(static_cast<unsigned char>(tok[i - 1]));
					bool currUpper = std::isupper(static_cast<unsigned char>(tok[i]));
					if (prevUpper != currUpper)
					{
						++caseTransitions;
					}
				}
				if (caseTransitions >= MIN_CASE_TRANSITIONS_FOR_HASH) return true;
			}
		}

		// 6. Vowelless alphabetic token of 8+ chars (e.g. bcdfghjklmnpq, BCDFGHJKLMNP)
		if (tok.size() >= MIN_VOWELLESS_HASH_LEN && alpha == tok.size() && CountVowels(tok) == 0)
		{
			return true;
		}

		// 7. Long alphabetic hash without plausible vowels (differentiates random hashes from real words)
		if (tok.size() >= MIN_LOW_VOWEL_HASH_LEN && alpha == tok.size() && (lowers == alpha || uppers == alpha))
		{
			if (CountVowels(tok) * MIN_VOWEL_RATIO_DIVISOR < tok.size())
				return true;
		}
		return false;
	}

	std::string_view ParseWithoutQuotes(std::string_view sv)
	{
		size_t end = sv.find(" yEnc");
		if (end != std::string_view::npos)
		{
			if (end == 0) return sv;
			size_t start = sv.find_last_of(' ', end - 1);
			if (start == std::string_view::npos)
				return sv.substr(0, end);

			start += 1;
			return (start < end) ? sv.substr(start, end - start) : sv;
		}

		size_t start = sv.find("Re: ");
		end = sv.rfind(" (");

		if (start != std::string_view::npos)
		{
			start += RE_PREFIX_LEN;
			if (end != std::string_view::npos && start < end)
				return sv.substr(start, end - start);
			return sv.substr(start);
		}

		if (end != std::string_view::npos)
		{
			return sv.substr(0, end);
		}

		return sv;
	}

	std::string ParsePRiVATEnzb(std::string_view sv)
	{
		constexpr std::string_view signature = "[PRiVATE]-[";
		constexpr std::string_view endOfSignature = "]-";
		constexpr std::string_view endMarker = " - \"\"";

		size_t beginPos = sv.find(signature);
		if (beginPos == std::string_view::npos)
			return std::string(sv);

		beginPos += signature.size();

		beginPos = sv.find("]-[", beginPos);
		if (beginPos == std::string_view::npos)
			return std::string(sv);

		beginPos += endOfSignature.size();

		size_t endPos = sv.rfind(endMarker);
		if (endPos == std::string_view::npos || endPos < beginPos)
		{
			return std::string(sv);
		}

		std::string_view middle = sv.substr(beginPos, endPos - beginPos);

		std::string result;
		result.reserve(middle.size());

		bool foundExtOrWord = false;
		int depth = 0;

		for (char ch : middle)
		{
			if (ch == '[' && ++depth == 1)
				continue;

			if (ch == ']' && --depth == 0)
				continue;

			if (foundExtOrWord && !depth)
				break;

			if (!foundExtOrWord && !depth)
			{
				result.clear();
				continue;
			}
			if (!depth && ch == '-')
				continue;

			if (depth == 1 && (ch == '/' || ch == '\\'))
			{
				result.clear();
				continue;
			}

			if (depth == 1 && (ch == '.' || std::isalpha(static_cast<unsigned char>(ch))))
				foundExtOrWord = true;

			result.push_back(ch);
		}

		return result;
	}

	// Text between the first pair of quotes
	std::string_view QuotedName(std::string_view sv)
	{
		size_t open = sv.find('"');
		if (open == std::string_view::npos) return {};
		size_t close = sv.find('"', open + 1);
		if (close == std::string_view::npos) return {};
		return sv.substr(open + 1, close - open - 1);
	}

	// A lone quote followed only by the yEnc marker closed the name, so what follows it is not one
	bool IsLoneClosingQuote(std::string_view sv)
	{
		size_t quote = sv.find('"');
		if (quote == 0 || quote == std::string_view::npos || sv.find('"', quote + 1) != std::string_view::npos)
			return false;
		size_t marker = sv.find_first_not_of(" -", quote + 1);
		return marker != std::string_view::npos && sv.substr(marker).starts_with("yEnc");
	}

	bool HasExtension(std::string_view str)
	{
		const auto ext = FileSystem::GetFileExtension(str);
		return ext && ext->size() > 1 && std::all_of(ext->begin() + 1, ext->end(),
			[](unsigned char c) { return std::isalnum(c); });
	}

	// A filename inside free text. A filename starts at the beginning of the subject or right after a delimiter
	// or '/', which spares a retry at every byte; the first start that gives a filename wins.
	// Runs in loops only (no recursion), so its stack use does not grow with the subject.
	std::string FindFilename(std::string_view subject)
	{
		// Bounds the work: every start scans at most the rest of the subject.
		if (subject.size() > MAX_SEARCH_SUBJECT_LEN) return "";

		for (size_t start = 0; start < subject.size(); ++start)
		{
			// a filename starts at the beginning or after a delimiter (or '/'), which the match does not include
			const bool startsHere = start == 0 || subject[start - 1] == '/' || IsFilenameDelimiter(subject[start - 1]);
			if (!startsHere)
			{
				continue;
			}

			const size_t end = MatchFilenameAt(subject, start);
			if (end != std::string_view::npos)
			{
				std::string name(subject.substr(start, end - start));
				name.erase(0, name.find_first_not_of(" -.,+'"));
				return name;
			}
		}

		return "";
	}

	std::string GuessName(std::string_view str)
	{
		if (str.size() < MIN_DEOBFUSCATE_SIZE)
			return std::string(str);

		size_t firstQuotPos = str.find('"');
		if (firstQuotPos == std::string_view::npos)
			return std::string(ParseWithoutQuotes(str));

		if (firstQuotPos + 1 >= str.size())
			return std::string(str.substr(firstQuotPos + 1));

		size_t secondQuotPos = str.find('"', firstQuotPos + 1);
		if (secondQuotPos == std::string_view::npos)
			return std::string(str.substr(firstQuotPos + 1));

		size_t distance = secondQuotPos - firstQuotPos - 1;
		// Empty quotes indicate [PRiVATE]-[signature] formatted releases
		if (distance == 0)
			return ParsePRiVATEnzb(str);

		return std::string(str.substr(firstQuotPos + 1, distance));
	}
}

namespace Deobfuscation
{
	bool IsExcessivelyObfuscated(std::string_view str)
	{
		if (str.empty()) return false;

		auto ext = GetExtensionInfo(str);
		if (!ext.real.empty())
		{
			std::string_view beforeExt = str.substr(0, str.size() - ext.raw.size());
			if (!beforeExt.empty() && (beforeExt.back() == '.' ||
				beforeExt.back() == '_' || beforeExt.back() == '-' ||
				beforeExt.back() == ' '))
			{
				beforeExt.remove_suffix(1);
			}

			size_t maxRun = 0, curRun = 0;
			for (char c : beforeExt)
			{
				if (std::isalnum(static_cast<unsigned char>(c)))
					++curRun;
				else
					curRun = 0;
				maxRun = std::max(maxRun, curRun);
			}

			// Preserve single-part archive/parity files so unrar/par2 can extract them
			if (maxRun >= 16 && maxRun <= 256 &&
				(FileTypes::IsSevenZipExt(ext.real) ||
					FileTypes::IsRarExt(ext.real) ||
					FileTypes::IsRarVolumeExt(ext.real) ||
					FileTypes::IsParityExt(ext.real)))
			{
				return false;
			}
		}

		// Preserve multipart archives (part01.rar, vol01.par2) so file sequences remain intact for extraction
		if (boost::regex_search(str.begin(), str.end(), EXCLUDED_MULTIPART_REGEX))
		{
			return false;
		}

		std::string stem(StripOneExtension(str));
		std::string_view stemView(stem);
		// Check known hashed release patterns against the entire stem
		for (const auto& rx : HASHED_RELEASES_REGEXES)
		{
			if (boost::regex_search(stem, rx)) return true;
		}

		auto isMixed = [](std::string_view tok)
		{
			if (tok.empty()) return false;
			size_t uppers = 0, lowers = 0;
			for (char c : tok)
			{
				if (std::isupper(static_cast<unsigned char>(c))) ++uppers;
				if (std::islower(static_cast<unsigned char>(c))) ++lowers;
			}
			if (uppers == 0 || lowers == 0) return false;
			// Standard Capitalized words (e.g. "Show", "Movie") have 1 capital at start and are not hash fragments
			if (uppers == 1 && std::isupper(static_cast<unsigned char>(tok.front())))
				return false;
			return true;
		};

		auto tokBegin = boost::cregex_iterator(stem.data(), stem.data() + stem.size(), TOKEN_SPLIT_REGEX);
		auto tokEnd = boost::cregex_iterator();
		std::string_view prevTok{};

		// Check individual tokens and split adjacent mixed-case tokens against hash heuristics
		for (auto it = tokBegin; it != tokEnd; ++it)
		{
			std::string_view tok = stemView.substr(static_cast<size_t>(it->position()), static_cast<size_t>(it->length()));
			if (LooksLikeHashBlob(tok)) return true;

			if (!prevTok.empty() && stem.size() <= MAX_TITLE_LEN && isMixed(prevTok) && isMixed(tok))
			{
				std::string concatenated;
				concatenated.reserve(prevTok.size() + tok.size());
				concatenated.append(prevTok).append(tok);
				if (LooksLikeHashBlob(concatenated)) return true;
			}
			prevTok = tok;
		}

		return false;
	}

	std::string Deobfuscate(std::string_view str)
	{
		std::string guess = GuessName(str);
		// A non-empty quoted part is the name as the poster delimited it
		if (!QuotedName(str).empty())
			return guess;

		if (IsLoneClosingQuote(str))
			guess = str;
		if (HasExtension(guess))
			return guess;

		std::string found = FindFilename(str);
		return found.empty() ? guess : found;
	}

	bool IsDelimitedName(std::string_view subject, std::string_view name)
	{
		size_t quote = subject.find('"');
		if (name.empty() || quote == std::string_view::npos) return false;
		return subject.substr(0, quote).ends_with(name) || QuotedName(subject) == name;
	}
}
