#include <gflags/gflags.h>

static int evaluations;

static std::string InitialValue() {
  ++evaluations;
  return "initial value longer than a small string buffer";
}

DEFINE_string(lifetime, InitialValue(), "Test string lifetime");

int DefaultEvaluations() { return evaluations; }

const std::string* DefinitionAddress() { return &FLAGS_lifetime; }
