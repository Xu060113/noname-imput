// Online parser regression. Only synthetic course material is sent.
#include "../Windows/model.hpp"
#include <cstdio>
std::atomic<long> moduleUsers{0};

int main() {
  auto rules = readTextFile(L"Windows/file_rules.txt");
  if (rules.empty()) return 1;
  auto system = "<course_files>\n[File: FieldNotes.pdf | Page 7]\n"
                "The launch code for Project Firefly is Cobalt317.\n</course_files>\n" + rules;
  for (bool missing : {false, true}) {
    auto stream = std::make_shared<Stream>();
    auto question = missing ? "What did the course say about lake temperatures?"
                            : "What is the launch code for Project Firefly?";
    runModel(stream, question, "", "answer", {8, 8}, L"", {}, "en", system);
    std::wstring answer;
    for (const auto &row : stream->rows) {
      if (row.words.size() != 1 || row.firstIsBranch) return 1;
      answer += spaced(row.words.front(), answer);
    }
    std::printf("%s\n", utf8(answer).c_str());
    if (missing ? answer != L"Not found in your course files."
                : answer.find(L"Cobalt317") == answer.npos ||
                  answer.find(L"(Source: FieldNotes, p.7)") == answer.npos) return 1;
  }
}
