/* The Unix root (runtime/libc/root.c): "/usr" and the others are folders of
 * one Mac folder, and every item has one path.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <macspawn.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void __mac_root_again(void);

#ifdef USER
#include <Files.h>
#include <Folders.h>
/* In place of the system's: Ann Lee, a user of Multiple Users, uses the Mac.
   The folders are on the volume that the test starts on. */
static short volume_number;
pascal OSErr FindFolder(short vol, OSType kind, Boolean create, short *vref, long *dir) {
  CInfoPBRec pb;
  memset(&pb, 0, sizeof pb);
  pb.dirInfo.ioNamePtr = (StringPtr)(kind == 'cusr'   ? "\p:Users:Ann Lee"
                                     : kind == 'usrs' ? "\p:Users"
                                                      : "\p:Users:Ann Lee:Documents");
  pb.dirInfo.ioVRefNum = volume_number;
  pb.dirInfo.ioDrDirID = 2;
  (void)vol, (void)create;
  if ((kind != 'docs' && kind != 'cusr' && kind != 'usrs') || PBGetCatInfoSync(&pb) != noErr)
    return fnfErr;
  *vref = volume_number;
  *dir = pb.dirInfo.ioDrDirID;
  return noErr;
}
#endif

static int bad;

static void check(const char *what, int ok) {
  if (!ok)
    bad++;
  printf("%s: %s\n", what, ok ? "ok" : "FAILED");
}

static char start[1024];

/* The item at path is the one at real, a path from the test's folder. */
static int same(const char *path, const char *real) {
  char full[1200];
  struct stat a, b;
  snprintf(full, sizeof full, "%s/%s", start, real);
  if (stat(path, &a) != 0 || stat(full, &b) != 0) {
    printf("%s, %s: %s\n", path, full, strerror(errno));
    return 0;
  }
  return a.st_ino == b.st_ino && a.st_size == b.st_size;
}

static int is(const char *got, const char *want) {
  if (got && strcmp(got, want) == 0)
    return 1;
  printf("(%s, not %s) ", got ? got : strerror(errno), want);
  return 0;
}

static int cwd(const char *want) {
  char b[1024];
  return is(getcwd(b, sizeof b), want);
}

static int real(const char *path, const char *want) {
  char b[4096];
  return is(realpath(path, b), want);
}

/* How often name is in a folder; *others gets what else there is. */
static int listed(const char *path, const char *name) {
  DIR *d = opendir(path);
  struct dirent *e;
  int n = 0;
  while (d && (e = readdir(d)) != NULL)
    n += strcmp(e->d_name, name) == 0;
  if (d)
    closedir(d);
  return n;
}

int main(void) {
  static const char *folders[] = {"R", "R/usr", "R/usr/bin", "R/etc", "R/home", "R/home/mac", "R/tmp", "R/var", "R/own"};
  char root[1100], volume[64], text[1200], users[128];
  struct passwd *pw = NULL;
  struct stat st;
  unsigned i;
  int fd = -1;
  if (!getcwd(start, sizeof start))
    return 1;
  for (i = 0; i < sizeof folders / sizeof *folders; i++)
    mkdir(folders[i], 0777);
  snprintf(volume, sizeof volume, "%.*s", (int)strcspn(start + 1, "/") + 1, start);
  snprintf(root, sizeof root, "%s/R", start);
  (void)pw, (void)fd, (void)text, (void)users, (void)same, (void)real, (void)listed;
#ifdef NO_ROOT
  setenv("UNIX_ROOT", "", 1);
  check("no /usr without a root", stat("/usr", &st) < 0);
  check("no /Volumes without a root", stat("/Volumes", &st) < 0);
  check("the long path stays", chdir("R/usr") == 0 && (snprintf(text, sizeof text, "%s/usr", root), cwd(text)));
  check("up", chdir("..") == 0 && cwd(root));
#elif defined(USER)
  {
    WDPBRec wd;
    memset(&wd, 0, sizeof wd);
    PBHGetVolSync(&wd);
    volume_number = wd.ioWDVRefNum;
  }
  snprintf(users, sizeof users, "%s/Users/Ann Lee/Documents", volume);
  for (i = 0; i < 6; i++) {
    static const char *const part[] = {"/Users", "/Users/Ann Lee", "/Users/Ann Lee/Documents",
                                       "/Users/AnnLee", "/Users/AnnLee/Documents", "/Users/New"};
    snprintf(text, sizeof text, "%s%s", volume, part[i]);
    mkdir(text, 0777);
  }
  setenv("UNIX_ROOT", root, 1);
  __mac_root_again();
  pw = getpwuid(getuid());
  check("the user", pw && is(pw->pw_dir, "/home/annlee") && is(pw->pw_name, "annlee"));
  snprintf(text, sizeof text, "%s/Unix", users);
  check("the home is made", stat("/home/annlee", &st) < 0 && mkdir("/home/annlee", 0777) == 0 &&
                                stat(text, &st) == 0 && mkdir("/home/annlee/bin", 0777) == 0);
  check("cd", chdir("/home/annlee/bin") == 0 && cwd("/home/annlee/bin") && chdir("..") == 0 && cwd("/home/annlee"));
  snprintf(text, sizeof text, "%s/Unix/bin", users);
  check("realpath", real("bin", "/home/annlee/bin") && real(text, "/home/annlee/bin"));
  check("up to /home", same("/home/annlee/..", "R/home") && same("..", "R/home") && same("bin/../..", "R/home") &&
                           same("../mac", "R/home/mac") && stat("../..", &st) == 0 && st.st_ino == 1);
  check("the owner's too", same("/home/mac", "R/home/mac") && chdir("..") == 0 && cwd("/home"));
  check("from /home", chdir("/home") == 0 && stat("annlee/bin", &st) == 0 && same("mac", "R/home/mac"));
  check("ls /home", listed("/home", "annlee") == 1 && listed(".", "mac") == 1);
  /* Another user, whose name would be the same; and one who never logged in. */
  snprintf(text, sizeof text, "%s/Users/AnnLee/Documents/Unix", volume);
  check("another user's home", stat("/home/annlee2", &st) < 0 && mkdir("/home/annlee2", 0777) == 0 && stat(text, &st) == 0 &&
                                   chdir("/home/annlee2") == 0 && cwd("/home/annlee2") && listed("/home", "annlee2") == 1 &&
                                   listed("/home", "annlee") == 1 && stat("/home/new", &st) < 0 && listed("/home", "new") == 0);
  check("getpwnam", (pw = getpwnam("annlee2")) && is(pw->pw_dir, "/home/annlee2") && is(mac_user_account("annlee2"), "AnnLee") && !getpwnam("new") &&
                        (pw = getpwnam("annlee")) && is(pw->pw_dir, "/home/annlee"));
  check("cd back", chdir("..") == 0 && rmdir("/home/annlee2") == 0);
  /* The owner, by the name in LOGNAME: a server's session. */
  fd = open("/etc/passwd", O_WRONLY | O_CREAT | O_TRUNC, 0666);
  check("write /etc/passwd", fd >= 0 && write(fd, "kim:*:0:0::/home/kim:\n", 22) == 22 && close(fd) == 0);
  setenv("LOGNAME", "kim", 1);
  pw = getpwuid(getuid());
  check("the owner by LOGNAME", pw && is(pw->pw_dir, "/home/kim") && is(pw->pw_name, "kim"));
  setenv("LOGNAME", "annlee", 1);
  pw = getpwuid(getuid());
  check("the user by LOGNAME", pw && is(pw->pw_name, "annlee"));
  unsetenv("LOGNAME");
  /* An owner of the same name keeps "/home/NAME". */
  fd = open("/etc/passwd", O_WRONLY | O_TRUNC);
  check("the same name", fd >= 0 && write(fd, "annlee:*:0:0:::\n", 16) == 16 && close(fd) == 0 &&
                             (pw = getpwuid(getuid())) && is(pw->pw_name, "annlee2") && stat("/home/annlee2/bin", &st) == 0);
  unlink("/etc/passwd");
  rmdir("/home/annlee2/bin"), rmdir("/home/annlee2");
  chdir(start);
#else
  setenv("UNIX_ROOT", root, 1);
  __mac_root_again();
  fd = open("/usr/bin/tool", O_CREAT | O_WRONLY | O_TRUNC, 0777);
  check("a file is made", fd >= 0 && write(fd, "tool", 4) == 4 && close(fd) == 0);
  check("in the folder", same("/usr/bin/tool", "R/usr/bin/tool"));
  check("/bin is /usr/bin", same("/bin/tool", "R/usr/bin/tool") && same("/bin", "R/usr/bin"));
  check("each folder", same("/etc", "R/etc") && same("/home/mac", "R/home/mac") && same("/tmp", "R/tmp") &&
                           same("/usr", "R/usr") && same("/var/", "R/var"));
  check("up and down", same("/usr/../etc", "R/etc") && same("/usr/bin/../../etc/.", "R/etc") &&
                           same("/bin/../usr", "R/usr") && same("//usr//bin/", "R/usr/bin"));
  check("up from the top", stat("/usr/..", &st) == 0 && st.st_ino == 1 && stat("/usr/../..", &st) == 0 && st.st_ino == 1);
  check("what is not there", stat("/usr/none", &st) < 0 && errno == ENOENT && stat("/usrx", &st) < 0);
  check("the volumes", stat(volume, &st) == 0 && S_ISDIR(st.st_mode));
  snprintf(text, sizeof text, "/Volumes%s/R/etc", start);
  check("/Volumes", stat("/Volumes", &st) == 0 && S_ISDIR(st.st_mode) && same(text, "R/etc"));
  snprintf(text, sizeof text, "/Volumes%s/../../usr/bin", volume);
  check("up from /Volumes", same(text, "R/usr/bin"));
  check("ls /", listed("/", "usr") == 1 && listed("/", "bin") == 1 && listed("/", "Volumes") == 1 &&
                    listed("/", volume + 1) == 1 && listed("/", "own") == 0 && listed("/", "etc") == 1);
  check("ls /Volumes", listed("/Volumes", volume + 1) == 1 && listed("/Volumes", "usr") == 0);
  check("ls /bin", listed("/bin", "tool") == 1);
  check("cd /bin", chdir("/bin") == 0 && cwd("/usr/bin") && stat("tool", &st) == 0);
  check("../../etc", same("../../etc", "R/etc") && same("../bin/tool", "R/usr/bin/tool"));
  check("../../..", stat("../../..", &st) == 0 && st.st_ino == 1);
  snprintf(text, sizeof text, "../../%s", start + 1);
  check("to a volume", same(text, ""));
  check("cd ..", chdir("..") == 0 && cwd("/usr") && chdir("..") == 0 && cwd("/"));
  check("from /", same("usr/bin", "R/usr/bin") && chdir("Volumes") == 0 && cwd("/Volumes") &&
                      stat(volume + 1, &st) == 0 && stat("usr", &st) < 0 && chdir("..") == 0 && cwd("/"));
  check("cd by the long path", chdir(root) == 0 && cwd(root) && chdir("usr") == 0 && cwd("/usr"));
  snprintf(text, sizeof text, "%s/own", root);
  check("another folder there", chdir(text) == 0 && cwd(text));
  check("realpath", real("/bin/tool", "/usr/bin/tool") && real("/bin", "/usr/bin") && real("../usr/bin/../bin/tool", "/usr/bin/tool") &&
                        real("/", "/") && real("/Volumes", "/Volumes"));
  check("the root's folders are no file", mkdir("/", 0777) < 0 && errno == EEXIST && unlink("/usr") < 0 &&
                                              mkdir("/usr", 0777) < 0 && errno == EEXIST && rmdir("/Volumes") < 0);
  check("rename", rename("/bin/tool", "/tmp/tool2") == 0 && same("/tmp/tool2", "R/tmp/tool2"));
  pw = getpwuid(getuid());
  check("the user", pw && is(pw->pw_dir, "/home/mac") && is(pw->pw_name, "mac") && getpwnam("mac") == pw &&
                        !getpwnam("other") && !getpwuid(getuid() + 1));
  {
    static const struct { const char *text, *name; } files[] = {
        {"kirk:*:0:0:Kirk:/home/kirk:/usr/bin/bash\nann:*:1:1::/home/ann:\n", "kirk"}, {"a:", "a"},
        {"a23456789012345678901234567890b:x", "a23456789012345678901234567890b"},
        {"a23456789012345678901234567890bc:x", "mac"}, {"kirk", "mac"}, {"", "mac"}, {":x", "mac"}, {"a/b:x", "mac"}, {"a b:x", "mac"}};
    int ok = 1;
    for (i = 0; i < sizeof files / sizeof *files; i++) {
      fd = open("/etc/passwd", O_CREAT | O_WRONLY | O_TRUNC, 0666);
      ok &= fd >= 0 && write(fd, files[i].text, strlen(files[i].text)) >= 0 && close(fd) == 0;
      pw = getpwuid(getuid());
      snprintf(text, sizeof text, "/home/%s", files[i].name);
      ok &= pw && is(pw->pw_name, files[i].name) && is(pw->pw_dir, text);
    }
    check("the owner's name in /etc/passwd", ok);
    unlink("/etc/passwd");
  }
  unlink("/tmp/tool2");
  chdir(start);
#endif
  for (i = sizeof folders / sizeof *folders; i-- > 0;)
    rmdir(folders[i]);
  printf(bad ? "FAILED\n" : "all ok\n");
  return bad != 0;
}
