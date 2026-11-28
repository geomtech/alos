#include <stdint.h>
#include <sys/alos_process_control.h>
#include <unistd.h>

uintptr_t __stack_chk_guard;

static void fail(const char *message, size_t length) __attribute__((noreturn));
static void fail(const char *message, size_t length) {
  write(STDERR_FILENO, message, length);
  alos_process_exit(134);
}

void __stack_chk_init(void) {
  uintptr_t guard;
  if (getentropy(&guard, sizeof(guard)) != 0 || !guard) {
    static const char message[] = "stack-protector: secure guard unavailable\n";
    fail(message, sizeof(message) - 1);
  }
  __stack_chk_guard = guard;
}

void __stack_chk_fail(void) __attribute__((noreturn));
void __stack_chk_fail(void) {
  /* Adresse de retour dans la fonction dont le canari est corrompu : elle
     permet de symboliser la fonction fautive sans debogueur. */
  static const char prefix[] = "stack-protector: stack corruption detected at 0x";
  static const char digits[] = "0123456789abcdef";
  char message[sizeof(prefix) - 1 + 16 + 1];
  uintptr_t caller = (uintptr_t)__builtin_return_address(0);
  size_t length = 0;
  for (; length < sizeof(prefix) - 1; length++)
    message[length] = prefix[length];
  for (int shift = 60; shift >= 0; shift -= 4)
    message[length++] = digits[(caller >> shift) & 0xf];
  message[length++] = '\n';
  fail(message, length);
}
