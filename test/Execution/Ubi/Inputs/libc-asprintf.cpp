// SPDX-License-Identifier: Apache-2.0
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static int callVasprintf(char **Out, const char *Fmt, ...) {
  va_list Ap;
  va_start(Ap, Fmt);
  int Result = vasprintf(Out, Fmt, Ap);
  va_end(Ap);
  return Result;
}

int main() {
  char *Text = nullptr;
  int R = asprintf(&Text, "%s %d %.1f", "hi", 42, 3.5);
  printf("asprintf=%d text=[%s] len=%d\n", R, Text ? Text : "(null)",
         Text ? static_cast<int>(strlen(Text)) : -1);
  free(Text);

  char *Va = nullptr;
  int R2 = callVasprintf(&Va, "%c-%s-%d", 'A', "ok", 7);
  printf("vasprintf=%d text=[%s]\n", R2, Va ? Va : "(null)");
  free(Va);

  char *Empty = nullptr;
  int R3 = asprintf(&Empty, "%s", "");
  printf("empty=%d len=%d\n", R3, Empty ? static_cast<int>(strlen(Empty)) : -1);
  free(Empty);
  return 0;
}

extern "C" int nullStrp() { return asprintf(nullptr, "x"); }

extern "C" int nullFmt() {
  char *Text = nullptr;
  return asprintf(&Text, nullptr);
}

extern "C" int vasprintfNullStrp() { return callVasprintf(nullptr, "x"); }
