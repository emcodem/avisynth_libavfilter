#include "core/trace.h"

#include "core/engine.h"

#include <map>
#include <thread>

namespace lavfi {

namespace {
constexpr char kHeader[] = "# avslavfi log ";
}

std::shared_ptr<Trace> Trace::open(const std::string& path) {
  static std::mutex m;
  static std::map<std::string, std::weak_ptr<Trace>> known;
  std::lock_guard<std::mutex> l(m);
  const auto it = known.find(path);
  if (it != known.end())
    if (auto t = it->second.lock()) return t;
  if (it == known.end()) {
    std::ifstream old(path, std::ios::binary);
    std::string line;
    if (old && old.peek() != std::ifstream::traits_type::eof() &&
        (!std::getline(old, line) || line.compare(0, sizeof(kHeader) - 1, kHeader) != 0))
      throw Error("log: the file exists and is not a log of this plugin: " + path);
  }
  // (a script that is opened again in the same program goes on in the file)
  std::shared_ptr<Trace> t(new Trace(path, it != known.end()));
  known[path] = t;
  return t;
}

Trace::Trace(const std::string& path, bool append)
    : file_(path, append ? std::ios::app : std::ios::trunc), start_(Clock::now()) {
  if (!file_) throw Error("log: cannot write " + path);
  file_ << kHeader << "2\nfilter,kind,n,thread,start,fetch,wait,input,open,graph,output,made,fed,opens\n";
}

int Trace::add_filter(const std::string& description) {
  std::lock_guard<std::mutex> l(m_);
  std::string one_line = description;
  for (char& c : one_line)
    if (c == '\n' || c == '\r') c = ' ';
  file_ << "# filter " << ++filters_ << ": " << one_line << '\n';
  return filters_;
}

void Trace::add(int filter, const Request& r, const Stats& s) {
  const auto us = [](Clock::duration d) { return std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
  std::lock_guard<std::mutex> l(m_);
  file_ << filter << ',' << r.kind << ',' << r.n << ',' << std::this_thread::get_id() << ',' << us(r.arrived - start_)
        << ',' << us(r.fetched - r.arrived) << ',' << us(r.locked - r.fetched) << ',' << us(s.input) << ',' << us(s.open) << ','
        << us(r.made - r.locked - s.input - s.open) << ',' << us(r.done - r.made) << ',' << s.made << ',' << s.fed << ','
        << s.opens << '\n';
}

}  // namespace lavfi
