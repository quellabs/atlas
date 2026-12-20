#include "cli/password.h"

#include "core/util.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <termios.h>
#include <unistd.h>
#endif

/**
 * Switches whether what is typed shows on the screen.
 * @param on  whether it does
 */
static void show_typing(int on) {
#ifdef _WIN32
    DWORD  mode   = 0;
    HANDLE handle = GetStdHandle(STD_INPUT_HANDLE);
    if (GetConsoleMode(handle, &mode)) {
        SetConsoleMode(handle, on ? mode | ENABLE_ECHO_INPUT : mode & ~(DWORD)ENABLE_ECHO_INPUT);
    }
#else
    struct termios t;
    if (tcgetattr(STDIN_FILENO, &t) == 0) {
        t.c_lflag = on ? t.c_lflag | ECHO : t.c_lflag & ~(tcflag_t)ECHO;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    }
#endif
}

/**
 * Reads a password: from someone at a keyboard, without showing what they
 * type; or else the first line of what comes in. Exits if there is none, or
 * if it is too long.
 * @param question  what to ask someone at a keyboard
 * @param out       set to the password
 */
static void read_password(const char *question, char out[AT_PASSWORD_MAX + 2]) {
    int keyboard = isatty(fileno(stdin));
    if (keyboard) {
        printf("%s", question);
        fflush(stdout);
        show_typing(0);
    }

    const char *got = fgets(out, AT_PASSWORD_MAX + 2, stdin);
    if (keyboard) {
        show_typing(1);
        printf("\n");
    }
    if (!got) {
        at_die("no password was given");
    }

    size_t len = strcspn(out, "\r\n");
    if (len > AT_PASSWORD_MAX) {
        at_die("that is too long for a password: at most %d characters", AT_PASSWORD_MAX);
    }
    out[len] = '\0';
}

/**
 * Asks for a new password for an account, twice at a keyboard, and scrambles
 * it. What was typed goes nowhere.
 * @param account  the account
 * @param out      set to the scrambled password
 */
void at_ask_password(const char *account, char out[AT_PASSWORD_HASH]) {
    char password[AT_PASSWORD_MAX + 2], again[AT_PASSWORD_MAX + 2], question[128];
    snprintf(question, sizeof question, "Password for %s (it will not show): ", account);
    read_password(question, password);
    if (strlen(password) < AT_PASSWORD_MIN) {
        at_die("a password needs at least %d characters; several words make a good one", AT_PASSWORD_MIN);
    }

    /* Someone at a keyboard types it again, to catch a typo. */
    if (isatty(fileno(stdin))) {
        read_password("The same once more: ", again);
        if (strcmp(password, again) != 0) {
            at_die("those are not the same");
        }
    }

    int ok = at_password_hash(password, out);
    memset(password, 0, sizeof password);
    memset(again, 0, sizeof again);
    if (!ok) {
        at_die("cannot scramble the password");
    }
}
