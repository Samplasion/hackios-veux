/*
 * libhakios.app.dylib: code of ours inside an application, to find out why it dies (see inject.c
 * for how it gets there; build.sh's INJECT names the programs).
 *
 * An application that is launched and gone again in a third of a second leaves nothing behind here:
 * there is no crash reporter in this system, and what it writes on its standard error goes nowhere.
 * This gives it a standard error -- the console -- so that the Swift runtime's last words are read,
 * and says the frames of the stack when a signal kills it, under the dyld shared cache's slide,
 * which `ipsw dyld a2s <cache> <address>` turns back into names.
 */
#include <dispatch/dispatch.h>
#include <alloca.h>
#include <stdbool.h>
#include <spawn.h>
#include <sys/stat.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <execinfo.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL

static uintptr_t slide;
static int console = -1;
static const char *who = "?";

static void
say(const char *text, size_t length)
{
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, text, length);
}

static void
killed(int number, siginfo_t *info, void *context)
{
	void *frames[32];
	char line[900];
	int n = backtrace(frames, 32), k;

	(void)context;
	k = snprintf(line, sizeof(line), "hakios: %s: SIGNAL %d at %p (the cache's slide %#lx), the stack:", who, number,
	    info != NULL ? info->si_addr : NULL, (unsigned long)slide);
	for (int i = 0; i < n && k < (int)sizeof(line) - 24; i++) {
		k += snprintf(line + k, sizeof(line) - (size_t)k, " %#lx", (unsigned long)((uintptr_t)frames[i] - slide));
	}
	line[k++] = '\n';
	say(line, (size_t)k);
	signal(number, SIG_DFL);
	raise(number);
}

/*
 * Two things an application does on its way to a download, said out loud. Sileo queues a package and
 * nothing happens: no connection is made and no error is shown, so the question is how far it gets --
 * does it ask UIKit for a background task (a round trip to another daemon, which can wait for ever if
 * that daemon does not answer), and does it ever start a URL session task, for what address.
 */
static unsigned long (*begin_task)(id, SEL, id);
static void (*resume_task)(id, SEL);

static unsigned long
watched_begin_task(id self, SEL cmd, id handler)
{
	unsigned long task;
	char line[160];
	int n;

	n = snprintf(line, sizeof(line), "hakios: %s: asking UIKit for a background task\n", who);
	say(line, (size_t)(n > 0 ? n : 0));
	task = begin_task(self, cmd, handler);
	n = snprintf(line, sizeof(line), "hakios: %s: the background task is %lu\n", who, task);
	say(line, (size_t)(n > 0 ? n : 0));
	return task;
}

static void
watched_resume_task(id self, SEL cmd)
{
	const char *(*string)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *url = "?";
	char line[700];
	id request, address, text;
	int n;

	request = get(self, sel_registerName("originalRequest"));
	address = request != NULL ? get(request, sel_registerName("URL")) : NULL;
	text = address != NULL ? get(address, sel_registerName("absoluteString")) : NULL;
	if (text != NULL) {
		url = string(text, sel_registerName("UTF8String"));
	}
	n = snprintf(line, sizeof(line), "hakios: %s: starting a session task for %s\n", who,
	    url != NULL ? url : "?");
	say(line, (size_t)(n > 0 ? n : 0));
	resume_task(self, cmd);
}

/*
 * One setting of Sileo's, set for it at every start: "Show Packages From Canister" (ShowProvisional,
 * on by default). Canister is the search service Sileo asks about packages, and where its servers
 * cannot be reached the asking never stops -- 3810 session tasks in two minutes in one run here,
 * and the download of a package never gets its turn among them. With the setting off Sileo keeps to
 * the repositories themselves, which work. The prefix lives in memory and is new at every boot, so
 * there is nowhere to keep this but here. It is done on the main queue, not here in the library's
 * own initializer: at that point Foundation is loaded but has not run its own initializers yet, and
 * asking it for the defaults then kills the application before it says a word.
 */
static void
keep_to_the_repositories(void)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*from_text)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	void (*set_bool)(id, SEL, signed char, id) = (void (*)(id, SEL, signed char, id))objc_msgSend;
	id defaults = (id)objc_getClass("NSUserDefaults");
	id key = from_text((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "ShowProvisional");

	if (defaults == NULL || key == NULL) {
		return;
	}
	defaults = get(defaults, sel_registerName("standardUserDefaults"));
	if (defaults != NULL) {
		set_bool(defaults, sel_registerName("setBool:forKey:"), 0, key);
		say("hakios: Sileo: its Canister search is turned off (it is not reachable here)\n", 73);
	}
}

/*
 * apt-get install, not its simulation (-s...): the one that ends in "Unable to fetch some archives"
 * when Sileo runs it and installs the package when a terminal runs the same command.
 */
static int
apt_install(char *const argv[])
{
	int install = 0;

	if (argv == NULL || argv[0] == NULL || strcmp(argv[0], "apt-get") != 0) {
		return 0;
	}
	for (int i = 1; argv[i] != NULL; i++) {
		if (argv[i][0] == '-' && argv[i][1] == 's') {
			return 0;
		}
		install |= strcmp(argv[i], "install") == 0;
	}
	return install;
}

/*
 * What apt says goes to Sileo, which shows a line of it at most. Run the same apt-get, with the same
 * descriptors, credential and environment, under a shell that first says on the console who it runs
 * as, what lies in apt's archives and what Sileo's index says of the package, and afterwards how apt
 * ended and what the archives hold then. This is how "Unable to fetch some archives" was found: the
 * archives were empty, Sileo's /bin/mv having never run.
 */
static int
spawn_apt_said(pid_t *pid, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[])
{
	static char script[] =
	    "exec 7>/dev/console; J=/var/jb\n"
	    "echo \"hakios: apt-get runs as $($J/usr/bin/id), in $(pwd)\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives $J/var/lib/apt/sileolists >&7 2>&1\n"
	    "for a in \"$@\"; do case $a in -*|install) ;; *) p=${a%%=*}\n"
	    "  echo \"hakios: $p in sileolists:\" >&7\n"
	    "  $J/usr/bin/grep -h -A30 \"^Package: $p\\$\" $J/var/lib/apt/sileolists/*Packages 2>&1 | $J/usr/bin/head -40 >&7 ;; esac; done\n"
	    "$J/usr/bin/apt-get \"$@\"\n"
	    "s=$?; echo \"hakios: apt-get exits $s; its archives after:\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives >&7 2>&1; exit $s\n";
	char *wrapped[96];
	int k = 0;

	for (int i = 0; envp != NULL && envp[i] != NULL; i++) {
		char line[600];
		int n = snprintf(line, sizeof(line), "hakios: %s: apt-get's environment: %s\n", who, envp[i]);

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	wrapped[k++] = "sh";
	wrapped[k++] = "-c";
	wrapped[k++] = script;
	wrapped[k++] = "apt-get";
	for (int i = 1; argv[i] != NULL && k < 95; i++) {
		wrapped[k++] = argv[i];
	}
	wrapped[k] = NULL;
	return posix_spawn(pid, "/var/jb/bin/sh", actions, attr, wrapped, envp);
}

/*
 * Every program the application starts, with its arguments. Sileo does everything to the system by
 * spawning its set-user-ID helper, which execs apt or dpkg; the arguments are the whole question
 * when apt's answer to Sileo differs from apt's answer on the command line.
 */
static int
watched_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	char line[1200];
	int n = snprintf(line, sizeof(line), "hakios: %s: (uid %d) spawns %s", who, (int)getuid(),
	    path != NULL ? path : "?");

	for (int i = 0; argv != NULL && argv[i] != NULL && n < (int)sizeof(line) - 40; i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", argv[i]);
	}
	/*
	 * The size of what it is about to move, while the file is still there: apt refuses the
	 * package Sileo puts in its archives ("Unable to fetch some archives") and takes the very
	 * same package when apt itself fetched it, so the first thing to know is whether the file
	 * is whole.
	 */
	if (argv != NULL && argv[0] != NULL && strcmp(argv[0], "mv") == 0 && argv[1] != NULL) {
		struct stat st;

		if (stat(argv[1], &st) == 0) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [%lld bytes]", (long long)st.st_size);
		} else {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [no such file]");
		}
	}
	n += snprintf(line + n, sizeof(line) - (size_t)n, "\n");
	say(line, (size_t)n);
	if (apt_install(argv)) {
		return spawn_apt_said(pid, actions, attr, argv, envp);
	}
	n = posix_spawn(pid, path, actions, attr, argv, envp);
	if (n != 0) {
		char said[300];
		int k = snprintf(said, sizeof(said), "hakios: %s: ... and that spawn failed: %s\n", who, strerror(n));

		say(said, (size_t)(k < (int)sizeof(said) ? k : (int)sizeof(said) - 1));
	}
	return n;
}

/*
 * A file the application moves or copies itself (NSFileManager, under Swift's FileManager), when it
 * fails: from where, to where, and what the error says. Sileo moves each download into place this
 * way, and says only "The operation couldn't be completed. No such file or directory".
 */
static const char *
text_of(id object)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *(*utf8)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id text;

	if (object == NULL) {
		return "(nil)";
	}
	text = (class_respondsToSelector(object_getClass(object), sel_registerName("path")) ?
	    get(object, sel_registerName("path")) : get(object, sel_registerName("description")));
	return text != NULL ? utf8(text, sel_registerName("UTF8String")) : "?";
}

static signed char (*move_url)(id, SEL, id, id, id *), (*copy_url)(id, SEL, id, id, id *);
static signed char (*move_path)(id, SEL, id, id, id *), (*copy_path)(id, SEL, id, id, id *);

static signed char
file_said(const char *what, signed char ok, id from, id to, id error)
{
	if (!ok) {
		char line[1400];
		int n = snprintf(line, sizeof(line), "hakios: %s: %s %s -> %s failed: %s\n", who, what, text_of(from),
		    text_of(to), error != NULL ? text_of(error) : "(no error given)");

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	return ok;
}

static signed char
watched_move_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_move_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

static id (*original_dict_init)(id self, SEL cmd, const id *objects, const id *keys, unsigned long count);

static id
watched_dict_init(id self, SEL cmd, const id *objects, const id *keys, unsigned long count)
{
	if (objects != NULL && keys != NULL && count > 0) {
		bool has_nil = false;
		for (unsigned long i = 0; i < count; i++) {
			if (objects[i] == NULL || keys[i] == NULL) {
				has_nil = true;
				break;
			}
		}
		if (has_nil) {
			id *new_objects = alloca(sizeof(id) * count);
			id *new_keys = alloca(sizeof(id) * count);
			unsigned long valid_count = 0;

			for (unsigned long i = 0; i < count; i++) {
				if (objects[i] != NULL && keys[i] != NULL) {
					new_objects[valid_count] = objects[i];
					new_keys[valid_count] = keys[i];
					valid_count++;
				} else {
					char line[512];
					int n = snprintf(line, sizeof(line),
					    "hakios: %s: caught nil in dictionary at index %lu of %lu (key=%s, obj=%p), dropped\n",
					    who, i, count, text_of(keys[i]), objects[i]);
					say(line, (size_t)(n > 0 ? n : 0));
				}
			}
			return original_dict_init(self, cmd, new_objects, new_keys, valid_count);
		}
	}
	return original_dict_init(self, cmd, objects, keys, count);
}

static id (*original_array_init)(id self, SEL cmd, const id *objects, unsigned long count);

static id
watched_array_init(id self, SEL cmd, const id *objects, unsigned long count)
{
	if (objects != NULL && count > 0) {
		bool has_nil = false;
		for (unsigned long i = 0; i < count; i++) {
			if (objects[i] == NULL) {
				has_nil = true;
				break;
			}
		}
		if (has_nil) {
			id *new_objects = alloca(sizeof(id) * count);
			unsigned long valid_count = 0;

			for (unsigned long i = 0; i < count; i++) {
				if (objects[i] != NULL) {
					new_objects[valid_count++] = objects[i];
				} else {
					char line[256];
					int n = snprintf(line, sizeof(line),
					    "hakios: %s: caught nil in array at index %lu of %lu, dropped\n",
					    who, i, count);
					say(line, (size_t)(n > 0 ? n : 0));
				}
			}
			return original_array_init(self, cmd, new_objects, valid_count);
		}
	}
	return original_array_init(self, cmd, objects, count);
}

static void (*original_dict_set)(id self, SEL cmd, id object, id key);

static void
watched_dict_set(id self, SEL cmd, id object, id key)
{
	if (key == NULL) {
		say("hakios: caught nil key in setObject:forKey:\n", 40);
		return;
	}
	if (object == NULL) {
		char line[256];
		int n = snprintf(line, sizeof(line), "hakios: %s: caught nil object in setObject:forKey: (key=%s), removed\n",
		    who, text_of(key));
		say(line, (size_t)(n > 0 ? n : 0));
		id (*remove)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
		remove(self, sel_registerName("removeObjectForKey:"), key);
		return;
	}
	original_dict_set(self, cmd, object, key);
}

static void (*original_dict_set_subscript)(id self, SEL cmd, id object, id key);

static void
watched_dict_set_subscript(id self, SEL cmd, id object, id key)
{
	if (key == NULL) {
		say("hakios: caught nil key in setObject:forKeyedSubscript:\n", 50);
		return;
	}
	if (object == NULL) {
		char line[256];
		int n = snprintf(line, sizeof(line), "hakios: %s: caught nil object in setObject:forKeyedSubscript: (key=%s), removed\n",
		    who, text_of(key));
		say(line, (size_t)(n > 0 ? n : 0));
		id (*remove)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
		remove(self, sel_registerName("removeObjectForKey:"), key);
		return;
	}
	original_dict_set_subscript(self, cmd, object, key);
}

static void (*original_array_insert)(id self, SEL cmd, id object, unsigned long index);

static void
watched_array_insert(id self, SEL cmd, id object, unsigned long index)
{
	if (object == NULL) {
		char line[256];
		int n = snprintf(line, sizeof(line), "hakios: %s: caught nil in insertObject:atIndex: (%lu), ignored\n", who, index);
		say(line, (size_t)(n > 0 ? n : 0));
		return;
	}
	original_array_insert(self, cmd, object, index);
}

static void (*original_array_add)(id self, SEL cmd, id object);

static void
watched_array_add(id self, SEL cmd, id object)
{
	if (object == NULL) {
		char line[256];
		void *frames[8];
		int count = backtrace(frames, 8);
		int n = snprintf(line, sizeof(line), "hakios: %s: caught nil in addObject:, ignored; called from", who);

		for (int i = 1; i < count && n > 0 && n < (int)sizeof(line) - 24; i++) {     /* (addresses as in the cache's file) */
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %#lx", (unsigned long)((uintptr_t)frames[i] - slide));
		}
		n += snprintf(line + n, sizeof(line) - (size_t)n, "\n");
		say(line, (size_t)(n > 0 ? n : 0));
		return;
	}
	original_array_add(self, cmd, object);
}

static id (*original_url_init)(id self, SEL cmd, id path);

static id
watched_url_init(id self, SEL cmd, id path)
{
	if (path == NULL) {
		say("hakios: caught nil path in initFileURLWithPath:\n", 47);
		return NULL;
	}
	return original_url_init(self, cmd, path);
}

static id (*original_url_is_dir_init)(id self, SEL cmd, id path, signed char is_dir);

static id
watched_url_is_dir_init(id self, SEL cmd, id path, signed char is_dir)
{
	if (path == NULL) {
		say("hakios: caught nil path in initFileURLWithPath:isDirectory:\n", 59);
		return NULL;
	}
	return original_url_is_dir_init(self, cmd, path, is_dir);
}

static void (*original_gallery_did_load)(id self, SEL cmd);

static void
watched_gallery_did_load(id self, SEL cmd)
{
	say("hakios: PosterBoard: PBFGalleryViewController viewDidLoad called!\n", 67);
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id provider = get(self, sel_registerName("dataProvider"));
	if (provider != NULL) {
		id sections = get(provider, sel_registerName("orderedSectionIdentifiers"));
		char line[512];
		int n = snprintf(line, sizeof(line), "hakios: PosterBoard: gallery sections: %s\n", text_of(sections));
		say(line, (size_t)(n > 0 ? n : 0));
	}
	original_gallery_did_load(self, cmd);
}

static void (*original_gallery_appear)(id self, SEL cmd, signed char animated);

static void
watched_gallery_appear(id self, SEL cmd, signed char animated)
{
	say("hakios: PosterBoard: PBFGalleryViewController viewWillAppear called!\n", 69);
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id provider = get(self, sel_registerName("dataProvider"));
	if (provider != NULL) {
		id sections = get(provider, sel_registerName("orderedSectionIdentifiers"));
		char line[512];
		int n = snprintf(line, sizeof(line), "hakios: PosterBoard: gallery sections: %s\n", text_of(sections));
		say(line, (size_t)(n > 0 ? n : 0));
	}
	original_gallery_appear(self, cmd, animated);
}

static void (*original_set_ordered_sections)(id self, SEL cmd, id sections);

static void
watched_set_ordered_sections(id self, SEL cmd, id sections)
{
	char line[512];
	int n = snprintf(line, sizeof(line), "hakios: PosterBoard: setOrderedSectionIdentifiers: %s\n", text_of(sections));
	say(line, (size_t)(n > 0 ? n : 0));
	original_set_ordered_sections(self, cmd, sections);
}

static id (*original_ordered_sections)(id self, SEL cmd);

static id
watched_ordered_sections(id self, SEL cmd)
{
	id res = original_ordered_sections(self, cmd);
	char line[512];
	int n = snprintf(line, sizeof(line), "hakios: PosterBoard: orderedSectionIdentifiers: %s\n", text_of(res));
	say(line, (size_t)(n > 0 ? n : 0));
	return res;
}

extern void __assert_rtn(const char *, const char *, int, const char *) __attribute__((noreturn));

static void
watched_uncaught_exception(id exception)
{
	char line[512];
	int n = snprintf(line, sizeof(line), "hakios: %s: UNCAUGHT EXCEPTION: %s\n", who, text_of(exception));
	say(line, (size_t)(n > 0 ? n : 0));
}

static void
watched_assert_rtn(const char *func, const char *file, int line, const char *failedexpr)
{
	char msg[512];
	int n = snprintf(msg, sizeof(msg), "hakios: %s: ASSERTION FAILED: %s in %s (%s:%d)\n",
	    who, failedexpr ? failedexpr : "", func ? func : "", file ? file : "", line);
	say(msg, (size_t)(n > 0 ? n : 0));
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} spawn_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)watched_spawn, (const void *)posix_spawn
};

__attribute__((used)) static struct {
	const void *ours, *theirs;
} assert_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)watched_assert_rtn, (const void *)__assert_rtn
};

/*
 * The pictures PosterBoard keeps of its posters, as PNG rather than ATX (ASTC in a container of chunks): it maps each one back after
 * writing it, and ImageIO's reading of the ATX runs past the end of the file, SIGBUS in IterateChunks() under
 * -[PBFPosterSnapshotter _lock_storeImage:definition:error:] (8 times in 7 runs, logs/110557-run.log).
 */
static id
poster_picture_format(id self, __unused SEL selector)
{
	static bool told;

	if (!told) {
		told = true;
		say("hakios: PosterBoard: its posters' pictures are kept as PNG, not ATX\n", 68);
	}
	return ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("png"));
}

/* Put ours in the place of a method, keeping the one that was there. */
static void
watch(const char *name, const char *selector, IMP ours, void *theirs)
{
	Class class = objc_getClass(name);
	Method method = class != NULL ? class_getInstanceMethod(class, sel_registerName(selector)) : NULL;

	if (method != NULL && method_getImplementation(method) != ours) {
		*(IMP *)theirs = method_setImplementation(method, ours);
	}
}

/*
 * PosterBoard keeps the pictures of its posters in files and reads each back through a mapping of the file, whose first
 * page gave SIGBUS on the data volume (ATX pictures before, a PNG in run 190103, as the poster switcher opened). The file
 * is read into memory here instead. Why the mapping fails is the kernel's, and not known yet.
 */
static id (*original_create_image)(id self, SEL cmd, id *error);

static id
create_image(id self, SEL cmd, id *error)
{
	id url = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("url"));
	id data = ((id (*)(Class, SEL, id, unsigned long, id *))objc_msgSend)(objc_getClass("NSData"),
	    sel_registerName("dataWithContentsOfURL:options:error:"), url, 0, NULL);
	id image = data == NULL ? NULL : ((id (*)(Class, SEL, id))objc_msgSend)(objc_getClass("UIImage"), sel_registerName("imageWithData:"), data);

	return image != NULL ? image : original_create_image(self, cmd, error);
}

/*
 * MediaRemoteUI draws the player on the lock screen, and in a scene of its own the blurred picture behind it. That one is
 * Metal's: CoverSheetBackgroundView takes MediaCoreUI's MetalContext.shared and traps when there is none, the program goes,
 * the player with it, and the lock screen starts it again ("Loading..."). Our Metal plug-in shows its device to the window
 * server alone (HakiosMetalCA.m), so there is none. Without a device the scene is left empty: no view, no trap.
 */
static void (*original_backdrop_connect)(id self, SEL cmd, id scene, id session, id options);

static void
backdrop_connect(id self, SEL cmd, id scene, id session, id options)
{
	static const char none[] = "hakios: MediaRemoteUI: no Metal device: the picture behind the player is left out\n";
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id device = create != NULL ? create() : NULL;

	if (device == NULL) {
		say(none, sizeof(none) - 1);
		return;
	}
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	original_backdrop_connect(self, cmd, scene, session, options);
}

__attribute__((constructor))
static void
hakios_app_init(void)
{
	static const int signals[] = { SIGTRAP, SIGABRT, SIGILL, SIGSEGV, SIGBUS, SIGSYS };
	struct sigaction action = { 0 };
	const char *name = getprogname();
	char line[200];
	size_t length = 0;
	int n;

	if (name == NULL) {
		return;
	}
	who = name;
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	/*
	 * An application's standard error goes nowhere here, and that is where the Swift runtime says
	 * what it is about to die of ("Fatal error: ..."), so it is pointed at the console.
	 */
	console = open("/dev/console", O_WRONLY);
	if (console >= 0) {
		dup2(console, 2);
	}
	action.sa_sigaction = killed;
	action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND;
	sigemptyset(&action.sa_mask);
	for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaction(signals[i], &action, NULL);
	}
	void (*set_uncaught)(void (*)(id)) = (void (*)(void (*)(id)))dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
	if (set_uncaught != NULL) {
		set_uncaught(watched_uncaught_exception);
	}
	if (strcmp(name, "Sileo") == 0) {
		dispatch_async(dispatch_get_main_queue(), ^{ keep_to_the_repositories(); });
	}
	watch("UIApplication", "beginBackgroundTaskWithExpirationHandler:", (IMP)watched_begin_task, &begin_task);
	/*
	 * NSURLSessionTask alone: its subclasses inherit the very same method, and watching it twice
	 * would leave ours as the "original" of itself -- a call that never returns.
	 */
	watch("NSURLSessionTask", "resume", (IMP)watched_resume_task, &resume_task);
	watch("NSFileManager", "moveItemAtURL:toURL:error:", (IMP)watched_move_url, &move_url);
	watch("NSFileManager", "copyItemAtURL:toURL:error:", (IMP)watched_copy_url, &copy_url);
	watch("NSFileManager", "moveItemAtPath:toPath:error:", (IMP)watched_move_path, &move_path);
	watch("NSFileManager", "copyItemAtPath:toPath:error:", (IMP)watched_copy_path, &copy_path);
	watch("__NSPlaceholderDictionary", "initWithObjects:forKeys:count:", (IMP)watched_dict_init, &original_dict_init);
	watch("__NSPlaceholderArray", "initWithObjects:count:", (IMP)watched_array_init, &original_array_init);
	watch("__NSDictionaryM", "setObject:forKey:", (IMP)watched_dict_set, &original_dict_set);
	watch("__NSDictionaryM", "setObject:forKeyedSubscript:", (IMP)watched_dict_set_subscript, &original_dict_set_subscript);
	watch("__NSArrayM", "insertObject:atIndex:", (IMP)watched_array_insert, &original_array_insert);
	watch("__NSArrayM", "addObject:", (IMP)watched_array_add, &original_array_add);
	watch("NSURL", "initFileURLWithPath:", (IMP)watched_url_init, &original_url_init);
	watch("NSURL", "initFileURLWithPath:isDirectory:", (IMP)watched_url_is_dir_init, &original_url_is_dir_init);
	if (strcmp(name, "PosterBoard") == 0) {
		Class format = objc_getClass("PBUIImageOnDiskFormat");
		Method atx = format != NULL ? class_getClassMethod(format, sel_registerName("defaultATX")) : NULL;

		if (atx != NULL && class_getClassMethod(format, sel_registerName("png")) != NULL) {
			method_setImplementation(atx, (IMP)poster_picture_format);
		}
		watch("PBUIImageEncoder", "createUIImageWithError:", (IMP)create_image, &original_create_image);
	}
	if (strcmp(name, "MediaRemoteUI") == 0) {
		watch("_TtC13MediaRemoteUI21BackdropSceneDelegate", "scene:willConnectToSession:options:", (IMP)backdrop_connect,
		    &original_backdrop_connect);
	}
	watch("PBFGalleryViewController", "viewDidLoad", (IMP)watched_gallery_did_load, &original_gallery_did_load);
	watch("PBFGalleryViewController", "viewWillAppear:", (IMP)watched_gallery_appear, &original_gallery_appear);
	watch("PBFPosterGalleryDataProvider", "setOrderedSectionIdentifiers:", (IMP)watched_set_ordered_sections, &original_set_ordered_sections);
	watch("PBFPosterGalleryDataProvider", "orderedSectionIdentifiers", (IMP)watched_ordered_sections, &original_ordered_sections);
	n = snprintf(line, sizeof(line), "hakios: %s: started as uid %d (effective %d), watching for what kills it\n",
	    name, (int)getuid(), (int)geteuid());
	say(line, (size_t)(n > 0 ? n : 0));
}
