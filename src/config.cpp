// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <fstream>

namespace searchbot {
static std::string trim(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
static std::vector<std::string> splitCsv(const std::string& s) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i <= s.size()) {
    auto j = s.find(',', i);
    if (j == std::string::npos) j = s.size();
    std::string part = trim(s.substr(i, j - i));
    if (!part.empty()) out.push_back(part);
    if (j == s.size()) break;
    i = j + 1;
  }
  return out;
}
// Simple key = value config. Unknown keys are an error, so typos in
// safety-relevant settings (approved domains, delays) cannot pass silently.
bool Config::loadFile(const std::string& path, std::string& error) {
  std::ifstream f(path);
  if (!f) { error = "cannot open config: " + path; return false; }
  std::string line;
  int lineno = 0;
  while (std::getline(f, line)) {
    ++lineno;
    auto hash = line.find('#');
    if (hash != std::string::npos) line = line.substr(0, hash);
    line = trim(line);
    if (line.empty()) continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) {
      error = path + ":" + std::to_string(lineno) + ": expected key = value";
      return false;
    }
    std::string key = lower(trim(line.substr(0, eq)));
    std::string value = trim(line.substr(eq + 1));
    try {
      if (key == "user_agent") userAgent = value;
      else if (key == "user_agent_token") userAgentToken = value;
      else if (key == "approved_domains")
        for (auto& d : splitCsv(value)) approvedDomains.insert(lower(d));
      else if (key == "allow_subdomains") allowSubdomains = (lower(value) == "true");
      else if (key == "seeds")
        for (auto& s : splitCsv(value)) seeds.push_back(s);
      else if (key == "max_depth") maxDepth = std::stoi(value);
      else if (key == "max_pages") maxPages = std::stoul(value);
      else if (key == "per_host_delay_ms") perHostDelayMs = std::stoi(value);
      else if (key == "timeout_seconds") timeoutSeconds = std::stoi(value);
      else if (key == "max_bytes") maxBytes = std::stoul(value);
      else if (key == "max_retries") maxRetries = std::stoi(value);
      else if (key == "follow_sitemaps") followSitemaps = (lower(value) == "true");
      else if (key == "store") storeKind = lower(value);
      else if (key == "output_path") outputPath = value;
      else if (key == "search_api_url") searchApiUrl = value;
      else {
        error = path + ":" + std::to_string(lineno) + ": unknown key '" + key + "'";
        return false;
      }
    } catch (...) {
      error = path + ":" + std::to_string(lineno) + ": bad value for '" + key + "'";
      return false;
    }
  }
  return true;
}
}  // namespace searchbot
