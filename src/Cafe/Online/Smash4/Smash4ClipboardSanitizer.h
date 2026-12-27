// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Pure C++17 clipboard sanitizer for Smash 4 online keypad code prompts
// (DirectConnectCode, JoinRoomCode, RulesetCode). Zero Cemu/ImGui/OS dependencies
// so headless unit tests can verify every prompt mode and edge case directly.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Smash4Online
{
	enum class CodePromptKind : uint8_t;

	enum class ClipboardPromptKind : uint8_t
	{
		None = 0,
		WithFriendsMenu = 1,
		DirectConnectCode = 2,
		JoinRoomCode = 3,
		RoomRulesModal = 4,
		RankedPingPopup = 5,
		RulesetCode = 6,
	};

	namespace ClipboardDetail
	{
		inline constexpr bool IsJoinRoomCodeChar(char u) noexcept
		{
			return (u >= '2' && u <= '9') ||
			       (u >= 'A' && u <= 'Z' && u != 'I' && u != 'O');
		}

		inline constexpr bool IsRulesetConsonantChar(char u) noexcept
		{
			switch (u)
			{
			case 'B': case 'C': case 'D': case 'F': case 'G':
			case 'H': case 'J': case 'K': case 'L': case 'M':
			case 'N': case 'P': case 'Q': case 'R': case 'S':
			case 'T': case 'V': case 'W': case 'X': case 'Z':
				return true;
			default:
				return false;
			}
		}

		inline constexpr size_t MaxLenForClipboardPrompt(ClipboardPromptKind kind, bool isDirectAppend) noexcept
		{
			switch (kind)
			{
			case ClipboardPromptKind::JoinRoomCode:
				return 6u;
			case ClipboardPromptKind::RulesetCode:
				return 6u;
			case ClipboardPromptKind::DirectConnectCode:
				return isDirectAppend ? 10u : 12u;
			default:
				return 0u;
			}
		}

		// Returns true when line contains at least one non-whitespace, non-control character.
		// Treats ASCII space/tab, control bytes (< 0x20), and UTF-8 fullwidth space U+3000 as blank.
		inline bool IsLineNonEmpty(std::string_view line) noexcept
		{
			size_t i = 0u;
			while (i < line.size())
			{
				const unsigned char b0 = static_cast<unsigned char>(line[i]);
				if (b0 <= 0x20u)
				{
					++i;
					continue;
				}
				if (b0 == 0xE3u && i + 2u < line.size() &&
				    static_cast<unsigned char>(line[i + 1u]) == 0x80u &&
				    static_cast<unsigned char>(line[i + 2u]) == 0x80u)
				{
					i += 3u;
					continue;
				}
				return true;
			}
			return false;
		}

		inline std::string_view ExtractFirstNonEmptyLine(std::string_view raw) noexcept
		{
			size_t pos = 0u;
			while (pos < raw.size())
			{
				size_t end = pos;
				while (end < raw.size() && raw[end] != '\r' && raw[end] != '\n')
					++end;
				const std::string_view line = raw.substr(pos, end - pos);
				if (IsLineNonEmpty(line))
					return line;
				pos = end;
				while (pos < raw.size() && (raw[pos] == '\r' || raw[pos] == '\n'))
					++pos;
			}
			return {};
		}

		// Fold UTF-8 fullwidth ASCII (U+FF01..U+FF5E -> 0x21..0x7E), drop control chars (< 0x20)
		// and non-ASCII bytes (>= 0x7F), strip spaces/tabs, and uppercase ASCII letters.
		inline std::string FoldAndNormalizeAsciiUpper(std::string_view line)
		{
			std::string out;
			out.reserve(line.size());
			size_t i = 0u;
			while (i < line.size())
			{
				const unsigned char b0 = static_cast<unsigned char>(line[i]);
				if (b0 == 0xEFu && i + 2u < line.size())
				{
					const unsigned char b1 = static_cast<unsigned char>(line[i + 1u]);
					const unsigned char b2 = static_cast<unsigned char>(line[i + 2u]);
					char folded = '\0';
					if (b1 == 0xBCu && b2 >= 0x81u && b2 <= 0xBFu)
					{
						folded = static_cast<char>((b2 - 0x80u) + 0x20u);
					}
					else if (b1 == 0xBDu && b2 >= 0x80u && b2 <= 0x9Eu)
					{
						folded = static_cast<char>((b2 - 0x80u) + 0x60u);
					}
					if (folded != '\0')
					{
						if (folded >= 'a' && folded <= 'z')
							folded = static_cast<char>(folded - ('a' - 'A'));
						out.push_back(folded);
						i += 3u;
						continue;
					}
				}
				// Drop UTF-8 fullwidth space U+3000 explicitly.
				if (b0 == 0xE3u && i + 2u < line.size() &&
				    static_cast<unsigned char>(line[i + 1u]) == 0x80u &&
				    static_cast<unsigned char>(line[i + 2u]) == 0x80u)
				{
					i += 3u;
					continue;
				}
				// Drop control chars (< 0x20), spaces (0x20), DEL/non-ASCII (>= 0x7F).
				if (b0 <= 0x20u || b0 >= 0x7Fu)
				{
					++i;
					continue;
				}
				char ch = static_cast<char>(b0);
				if (ch >= 'a' && ch <= 'z')
					ch = static_cast<char>(ch - ('a' - 'A'));
				out.push_back(ch);
				++i;
			}
			return out;
		}
	} // namespace ClipboardDetail

	// Sanitize raw clipboard text for a keypad code prompt:
	//   - Takes the first non-empty line (stops at CR/LF)
	//   - Folds UTF-8 fullwidth ASCII (U+FF01..U+FF5E), drops < 0x20 and >= 0x7F
	//   - Strips spaces/tabs and uppercases ASCII
	//   - Strips optional "4g:" prefix on DirectConnectCode
	//   - Allows at most one '#' on DirectConnectCode
	//   - Applies prompt-specific charset filter and clamps to max prompt length
	//   - Returns empty string when no valid characters remain (caller leaves buffer untouched)
	inline std::string SanitizeClipboardForPrompt(ClipboardPromptKind kind,
	                                              std::string_view raw,
	                                              bool isDirectAppend = false)
	{
		const size_t maxLen = ClipboardDetail::MaxLenForClipboardPrompt(kind, isDirectAppend);
		if (maxLen == 0u || raw.empty())
			return {};

		const std::string_view firstLine = ClipboardDetail::ExtractFirstNonEmptyLine(raw);
		if (firstLine.empty())
			return {};

		std::string norm = ClipboardDetail::FoldAndNormalizeAsciiUpper(firstLine);
		std::string_view view(norm);

		if (kind == ClipboardPromptKind::DirectConnectCode &&
		    view.size() >= 3u && view[0] == '4' && view[1] == 'G' && view[2] == ':')
		{
			view.remove_prefix(3u);
		}

		std::string clean;
		clean.reserve(maxLen);
		bool seenHash = false;
		for (char ch : view)
		{
			if (clean.size() >= maxLen)
				break;
			if (kind == ClipboardPromptKind::JoinRoomCode)
			{
				if (ClipboardDetail::IsJoinRoomCodeChar(ch))
					clean.push_back(ch);
			}
			else if (kind == ClipboardPromptKind::RulesetCode)
			{
				if (ClipboardDetail::IsRulesetConsonantChar(ch))
					clean.push_back(ch);
			}
			else if (kind == ClipboardPromptKind::DirectConnectCode)
			{
				if (ch == '#')
				{
					if (seenHash)
						continue;
					seenHash = true;
					clean.push_back(ch);
				}
				else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))
				{
					clean.push_back(ch);
				}
			}
		}
		return clean;
	}

	inline std::string SanitizeClipboardForPrompt(CodePromptKind kind,
	                                              std::string_view raw,
	                                              bool isDirectAppend = false)
	{
		return SanitizeClipboardForPrompt(
			static_cast<ClipboardPromptKind>(static_cast<uint8_t>(kind)),
			raw, isDirectAppend);
	}
} // namespace Smash4Online
