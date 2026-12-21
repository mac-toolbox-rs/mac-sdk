/* Checks rename of the C library (runtime/libc/files.c): what it replaces,
 * what it refuses, and that no file is lost, also when a step of it fails.
 * Each rename has files of its own, with a different text in each, so a
 * file that is lost or in the wrong place shows. tests/run.sh runs it in
 * the simulators, and again with the text "fault" as standard input and
 * --fail N, which makes the Nth Delete, Rename or CatMove give an I/O
 * error. Then one rename may fail that works otherwise, and the files must
 * be where they were. It prints one "ok" line per check, the number of
 * renames that failed, then "all ok". It works in the current folder and
 * leaves its files there.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int failures, not_renamed, fault;

/* Prints one check's result, and counts the failures. */
static void check(const char *what, int ok) {
  printf("%s %s\n", ok ? "ok" : "FAILED", what);
  if (!ok)
    failures++;
}

/* Makes a file with a text. */
static void put(const char *path, const char *text) {
  FILE *f = fopen(path, "w");
  if (!f || fputs(text, f) < 0 || fclose(f) != 0) {
    printf("cannot make %s\n", path);
    failures++;
  }
}

/* Tells if the file at path has this text; NULL: that nothing is there. */
static int has(const char *path, const char *text) {
  char buf[64] = "";
  FILE *f = fopen(path, "r");
  size_t n;
  if (!f)
    return text == NULL;
  n = fread(buf, 1, sizeof buf - 1, f);
  buf[n] = 0;
  fclose(f);
  return text && strcmp(buf, text) == 0;
}

/* Tells if folder dir has an item with exactly this name, or, for part,
   one whose name starts with it. */
static int lists(const char *dir, const char *name, int part) {
  DIR *d = opendir(dir);
  struct dirent *e;
  int found = 0;
  while (d && (e = readdir(d)) != NULL)
    found |= part ? strncmp(e->d_name, name, strlen(name)) == 0 : strcmp(e->d_name, name) == 0;
  if (d)
    closedir(d);
  return found;
}

/* Tells if some file in the test's folders has this text. */
static int somewhere(const char *text) {
  static const char *const dirs[] = {".", "rn1", "rn2"};
  char path[300];
  unsigned i;
  int found = 0;
  for (i = 0; i < 3; i++) {
    DIR *d = opendir(dirs[i]);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL)
      if (e->d_type == DT_REG) {
        snprintf(path, sizeof path, "%s/%s", dirs[i], e->d_name);
        found |= has(path, text);
      }
    if (d)
      closedir(d);
  }
  return found;
}

/* A rename that works: from (with the text a) to to (with the text b, or
   NULL when nothing is there). If a step fails, both are as before. */
static void works(const char *what, const char *from, const char *to, const char *a, const char *b) {
  int ok;
  if (rename(from, to) == 0) {
    ok = has(to, a) && has(from, NULL) && (!b || !somewhere(b));
  } else {
    not_renamed++;
    printf("%s: errno %d\n", what, errno);
    ok = fault && errno == EIO && has(from, a) && has(to, b);
  }
  check(what, ok);
}

/* A rename of a file (with the text a) to another path of itself. */
static void itself(const char *what, const char *from, const char *to, const char *a) {
  int r = rename(from, to);
  if (r != 0) {
    not_renamed++;
    printf("%s: errno %d\n", what, errno);
  }
  check(what, (r == 0 || (fault && errno == EIO)) && has(from, a) && has(to, a));
}

/* A rename that must fail with this errno, and leave both files. After a
   fault, a file may be under another name, but it is there. */
static void fails(const char *what, const char *from, const char *to, int error, const char *a,
                  const char *b) {
  int r = rename(from, to), e = errno;
  int ok = r == -1 && (e == error || (fault && e == EIO));
  if (!ok)
    printf("%s: %d, errno %d\n", what, r, e);
  if (!fault)
    ok = ok && (!a || has(from, a)) && (!b || has(to, b));
  check(what, ok && (!a || somewhere(a)) && (!b || somewhere(b)));
}

/* A folder's rename: from has a file "in" with the text a. */
static void folder(const char *what, const char *from, const char *to, const char *a) {
  char in[80], out[80];
  int r;
  snprintf(in, sizeof in, "%s/in", from);
  snprintf(out, sizeof out, "%s/in", to);
  mkdir(from, 0755);
  put(in, a);
  r = rename(from, to);
  if (r != 0) {
    not_renamed++;
    printf("%s: errno %d\n", what, errno);
  }
  check(what, r == 0 ? has(out, a) && access(from, F_OK) != 0 : fault && errno == EIO && has(in, a));
}

int main(void) {
  char line[16] = "";
  struct stat st;
  int fd;
  if (fgets(line, sizeof line, stdin))
    fault = strncmp(line, "fault", 5) == 0;
  mkdir("rn1", 0755);
  mkdir("rn2", 0755);

  /* In one folder. */
  put("rn a", "1a");
  works("new name", "rn a", "rn b", "1a", NULL);
  put("rn c", "2a");
  put("rn d", "2b");
  works("replace", "rn c", "rn d", "2a", "2b");
  put("rn e", "3a");
  itself("to itself", "rn e", "rn e", "3a");
  put("rn f", "4a");
  itself("letter case", "rn f", "RN F", "4a");
  check("letter case changed", lists(".", "RN F", 0) || (fault && lists(".", "rn f", 0)));

  /* One folder, by two paths. */
  put("rn1/a", "5a");
  itself("two paths, itself", "rn1/a", "rn1/../rn1/a", "5a");
  put("rn1/b", "6a");
  itself("two paths, letter case", "rn1/b", "rn1/../rn1/B", "6a");
  check("two paths, letter case changed", lists("rn1", "B", 0) || (fault && lists("rn1", "b", 0)));
  put("rn1/c", "7a");
  works("two paths, new name", "rn1/c", "rn1/../rn1/d", "7a", NULL);
  put("rn1/e", "8a");
  put("rn1/f", "8b");
  works("two paths, replace", "rn1/e", "rn1/../rn1/f", "8a", "8b");

  /* Between folders. */
  put("rn1/g", "9a");
  works("out of a folder", "rn1/g", "rn g", "9a", NULL);
  put("rn h", "10a");
  works("into a folder, the same name", "rn h", "rn2/rn h", "10a", NULL);
  put("rn1/i", "11a");
  put("rn2/j", "11b");
  works("between folders, replace", "rn1/i", "rn2/j", "11a", "11b");
  put("rn1/k", "12a");
  put("rn2/k", "12b");
  works("between folders, the same name, replace", "rn1/k", "rn2/k", "12a", "12b");
  put("rn1/l", "13a");
  put("rn1/m", "13m");
  works("the new name is in the old folder too", "rn1/l", "rn2/m", "13a", NULL);
  check("and stays", has("rn1/m", "13m"));
  put("rn1/n", "14a");
  put("rn1/o", "14o");
  put("rn2/o", "14b");
  works("the same, replace", "rn1/n", "rn2/o", "14a", "14b");
  check("and stays", has("rn1/o", "14o"));
  put("rn1/p", "15a");
  works("between folders, letter case", "rn1/p", "rn2/P", "15a", NULL);

  /* Folders. */
  folder("folder", "rn dir a", "rn dir b", "16a");
  mkdir("rn dir d", 0755);
  folder("folder onto an empty folder", "rn dir c", "rn dir d", "17a");
  folder("folder into a folder", "rn dir e", "rn1/dir f", "18a");

  /* What it refuses. */
  put("rn1/x", "20b");
  fails("missing file onto a file", "rn1/none", "rn1/x", ENOENT, NULL, "20b");
  fails("missing file onto a file of another folder", "rn none", "rn1/x", ENOENT, NULL, "20b");
  fails("missing file", "rn none", "rn1/y", ENOENT, NULL, NULL);
  fails("into a missing folder", "rn1/x", "rn none/x", ENOENT, "20b", NULL);
  mkdir("rn dir g", 0755);
  fails("file onto a folder", "rn1/x", "rn dir g", EISDIR, "20b", NULL);
  check("the folder stays", stat("rn dir g", &st) == 0 && S_ISDIR(st.st_mode));
  fails("folder onto a file", "rn dir g", "rn1/x", ENOTDIR, NULL, "20b");
  mkdir("rn dir h", 0755);
  mkdir("rn dir h/in", 0755);
  fails("folder onto a full folder", "rn dir g", "rn dir h", ENOTEMPTY, NULL, NULL);
  fails("folder into itself", "rn dir h", "rn dir h/in/h", EINVAL, NULL, NULL);
  check("both folders stay", stat("rn dir g", &st) == 0 && (fault || stat("rn dir h/in", &st) == 0));
  put("rn1/q", "21a");
  put("rn1/r", "21b");
  chmod("rn1/r", 0444);
  fails("onto a locked file", "rn1/q", "rn1/r", EACCES, "21a", "21b");
  chmod("rn1/r", 0644);
  put("rn1/s", "22a");
  put("rn1/t", "22b");
  fd = open("rn1/t", O_RDONLY);
  fails("onto an open file", "rn1/s", "rn1/t", EBUSY, "22a", "22b");
  close(fd);
  put("rn2/s", "23a");
  put("rn1/u", "23b");
  fd = open("rn1/u", O_RDONLY);
  fails("onto an open file of another folder", "rn2/s", "rn1/u", EBUSY, "23a", "23b");
  close(fd);

  check("no free name is left", fault || (!lists(".", "~rename", 1) && !lists("rn1", "~rename", 1) &&
                                          !lists("rn2", "~rename", 1)));
  printf("%d not renamed\n", not_renamed);
  printf(failures ? "FAILED\n" : "all ok\n");
  return 0;
}
