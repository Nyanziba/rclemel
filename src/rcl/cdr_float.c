/* IEEE-754 bit casts for Rcl.Cdr (`uses {}` externals: pure, no runtime calls). */
#include <stdint.h>
#include <string.h>

int64_t rclem_f64_to_bits(double x) {
  int64_t bits;
  memcpy(&bits, &x, sizeof bits);
  return bits;
}

double rclem_f64_from_bits(int64_t bits) {
  double x;
  memcpy(&x, &bits, sizeof x);
  return x;
}

int32_t rclem_f32_to_bits(double x) {
  float f = (float)x;
  int32_t bits;
  memcpy(&bits, &f, sizeof bits);
  return bits;
}

double rclem_f32_from_bits(int32_t bits) {
  float f;
  memcpy(&f, &bits, sizeof f);
  return f;
}
