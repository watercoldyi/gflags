#include <gflags/gflags.h>

#include "test_util.h"

#ifdef GFLAGS_TEST_THREADS
#include <thread>
#endif

DECLARE_string(flagfile);
DECLARE_string(fromenv);
DECLARE_string(tryfromenv);

DEFINE_bool(enabled, false, "");
DEFINE_int32(timeout, 30, "");
DEFINE_uint32(limit, 10, "");
DEFINE_int64(offset, 0, "");
DEFINE_uint64(size_bytes, 0, "");
DEFINE_double(ratio, 1.0, "");
DEFINE_string(level, "info", "");

using namespace GFLAGS_NAMESPACE;
using std::string;

TEST_INIT

template <typename T>
void CheckRoundTrip(T* flag, const T& value) {
  static_assert(std::is_same_v<decltype(GetFlag(*flag)), T>);
  EXPECT_TRUE(SetFlag(flag, value));
  EXPECT_EQ(GetFlag(*flag), value);
}

TEST(FlagAccess, Types) {
  CheckRoundTrip(&FLAGS_enabled, true);
  CheckRoundTrip(&FLAGS_timeout, int32{-10});
  CheckRoundTrip(&FLAGS_limit, uint32{4000000000U});
  CheckRoundTrip(&FLAGS_offset, int64{-5000000000LL});
  CheckRoundTrip(&FLAGS_size_bytes, uint64{1} << 63);
  CheckRoundTrip(&FLAGS_ratio, 0.125);
  const string binary("a\0b", 3);
  CheckRoundTrip(&FLAGS_level, binary);
  const auto& saved = GetFlag(FLAGS_level);
  EXPECT_TRUE(SetFlag(&FLAGS_level, "debug"));
  EXPECT_EQ(saved, binary);
  EXPECT_EQ(GetFlag(FLAGS_level), "debug");
}

TEST(FlagAccess, ValidationAndState) {
  static int validations = 0;
  EXPECT_TRUE(RegisterFlagValidator(&FLAGS_timeout, [](const char*, int32 value) {
    ++validations;
    return value >= 0 && value <= GetFlag(FLAGS_timeout);
  }));
  EXPECT_FALSE(SetFlag(&FLAGS_timeout, -1));
  EXPECT_EQ(validations, 1);
  EXPECT_EQ(GetFlag(FLAGS_timeout), 30);
  EXPECT_TRUE(GetCommandLineFlagInfoOrDie("timeout").is_default);
  {
    FlagSaver save;
    EXPECT_TRUE(SetFlag(&FLAGS_timeout, 30));
    EXPECT_EQ(validations, 2);
    EXPECT_FALSE(GetCommandLineFlagInfoOrDie("timeout").is_default);
    SetCommandLineOptionWithMode("timeout", "15", SET_FLAG_IF_DEFAULT);
    EXPECT_EQ(GetFlag(FLAGS_timeout), 30);
  }
  EXPECT_TRUE(GetCommandLineFlagInfoOrDie("timeout").is_default);
  EXPECT_FALSE(SetCommandLineOption("timeout", "15").empty());
  EXPECT_EQ(GetFlag(FLAGS_timeout), 15);
  EXPECT_TRUE(SetFlag(&FLAGS_timeout, 5));
  string value;
  EXPECT_TRUE(GetCommandLineOption("timeout", &value));
  EXPECT_EQ(value, "5");
}

TEST(FlagAccess, InvalidTargets) {
  int32 local = 1;
  EXPECT_FALSE(SetFlag(&local, 2));
  EXPECT_EQ(local, 1);
  EXPECT_FALSE(SetFlag(static_cast<int32*>(nullptr), 1));
  EXPECT_FALSE(SetFlag(&FLAGS_level, nullptr));
  EXPECT_EQ(GetFlag(FLAGS_level), "info");
  for (auto* option : {&FLAGS_flagfile, &FLAGS_fromenv, &FLAGS_tryfromenv}) {
    EXPECT_FALSE(SetFlag(option, "ignored"));
    EXPECT_TRUE(GetFlag(*option).empty());
  }
}

#ifdef GFLAGS_TEST_THREADS
TEST(FlagAccess, ConcurrentStringCopies) {
  const string first(100, 'a');
  const string second(300, 'b');
  EXPECT_TRUE(SetFlag(&FLAGS_level, first));
  std::thread writer([&] {
    for (int i = 0; i < 2000; ++i) {
      EXPECT_FALSE(SetCommandLineOption("level", second.c_str()).empty());
      EXPECT_TRUE(SetFlag(&FLAGS_level, first));
    }
  });
  for (int i = 0; i < 2000; ++i) {
    auto copy = GetFlag(FLAGS_level);
    EXPECT_TRUE(copy == first || copy == second);
    EXPECT_TRUE(GetCommandLineOption("level", &copy));
    EXPECT_TRUE(copy == first || copy == second);
  }
  writer.join();
}
#endif

int main() {
  return RUN_ALL_TESTS();
}
