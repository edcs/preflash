// The header renames calls such as close(fd), and a C++ header read after it still has its
// own members by those names.
#include "lwip/sockets.h"

#include <fstream>

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

TEST(SocketsCpp, AFileStreamStillClosesAfterTheHeader) {
  const char* dir = std::getenv("TMPDIR");
  const std::string path = std::string(dir && *dir ? dir : ".") + "/preflash-sockets-cpp-test.txt";
  std::ofstream out(path);
  ASSERT_TRUE(out.is_open());
  out << "kept";
  out.close();
  EXPECT_FALSE(out.is_open());

  std::ifstream in(path);
  std::string text;
  in >> text;
  in.close();
  EXPECT_EQ(text, "kept");
  std::remove(path.c_str());
}
