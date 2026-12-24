/**
 * @file src/sunbeam_string_utils.h
 * @brief Lightweight header-only ASCII string trimming, lowercasing, and case-insensitive helpers.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace sunbeam::string_utils {
  /**
   * @brief Trim leading and trailing ASCII whitespace without allocating.
   */
  inline std::string_view trim_ascii_view(std::string_view s) {
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
      ++start;
    }
    std::size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
      --end;
    }
    return s.substr(start, end - start);
  }

  /**
   * @brief Return a copy of @p s with leading and trailing ASCII whitespace removed.
   */
  inline std::string trim_ascii(std::string_view s) {
    return std::string(trim_ascii_view(s));
  }

  /**
   * @brief Return a lowercase ASCII copy of @p s.
   */
  inline std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return out;
  }

  /**
   * @brief Return true if @p a and @p b are equal ignoring ASCII case.
   */
  inline bool equals_ignore_case_ascii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
      return false;
    }
    return std::equal(a.begin(), a.end(), b.begin(), [](char lhs, char rhs) {
      return std::tolower(static_cast<unsigned char>(lhs)) == std::tolower(static_cast<unsigned char>(rhs));
    });
  }

  /**
   * @brief Return true if @p haystack contains @p needle ignoring ASCII case.
   *        Returns false when @p needle is empty.
   */
  inline bool contains_ignore_case_ascii(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) {
      return false;
    }
    const auto it = std::search(
      haystack.begin(),
      haystack.end(),
      needle.begin(),
      needle.end(),
      [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
      }
    );
    return it != haystack.end();
  }
}  // namespace sunbeam::string_utils
