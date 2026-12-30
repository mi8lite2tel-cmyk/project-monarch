// A libudev.so.1 for the program: the list of devices, from which games learn about gamepads.
// SDL 2 before 2.0.14 does not even start without it. The library of a Linux system cannot do
// this on a phone: it reads /run/udev and listens to the kernel, and Android does
// not have the one and forbids the other. There is at most one device here, the gamepad of bridge/gamepad.
// Nothing is ever plugged in or out: the pad is there from the start, played with or not.
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define NODE "/dev/input/event31"
#define PLACE "/sys/devices/virtual/input/input31/event31"

struct udev_list_entry { const char *name, *value; struct udev_list_entry* next; };
struct udev { int uses; };
struct udev_device { int uses; struct udev* of; };
struct udev_enumerate { int uses; struct udev* of; unsigned asked, met; struct udev_list_entry found; };
struct udev_monitor { int uses; struct udev* of; int fd; };

static const struct udev_list_entry kProperties[] = {
    {"DEVNAME", NODE, NULL}, {"DEVPATH", PLACE + 4, NULL}, {"ID_BUS", "usb", NULL}, {"ID_INPUT", "1", NULL},
    {"ID_INPUT_JOYSTICK", "1", NULL}, {"ID_MODEL_ID", "028e", NULL}, {"ID_VENDOR_ID", "045e", NULL}, {"SUBSYSTEM", "input", NULL}};

static const char* property(const char* name) {
  for (size_t i = 0; name && i < sizeof kProperties / sizeof *kProperties; i++) if (!strcmp(kProperties[i].name, name)) return kProperties[i].value;
  return NULL;
}
static int hasPad(void) { struct stat s; return !stat(NODE, &s) && S_ISCHR(s.st_mode); }
static void* object(size_t size) { int* o = calloc(1, size); if (o) *o = 1; return o; }  // every object starts with its number of uses

#define COUNTED(type, free_more) \
  EXPORT struct type* type##_ref(struct type* o) { if (o) __atomic_add_fetch(&o->uses, 1, __ATOMIC_RELAXED); return o; } \
  EXPORT struct type* type##_unref(struct type* o) { if (o && !__atomic_sub_fetch(&o->uses, 1, __ATOMIC_ACQ_REL)) { free_more; free(o); } return NULL; }
COUNTED(udev, (void)0)
COUNTED(udev_device, udev_unref(o->of))
COUNTED(udev_enumerate, udev_unref(o->of))
COUNTED(udev_monitor, (close(o->fd), udev_unref(o->of)))

EXPORT struct udev* udev_new(void) { return object(sizeof(struct udev)); }

// ---- lists

EXPORT struct udev_list_entry* udev_list_entry_get_next(struct udev_list_entry* e) { return e ? e->next : NULL; }
EXPORT const char* udev_list_entry_get_name(struct udev_list_entry* e) { return e ? e->name : NULL; }
EXPORT const char* udev_list_entry_get_value(struct udev_list_entry* e) { return e ? e->value : NULL; }
EXPORT struct udev_list_entry* udev_list_entry_get_by_name(struct udev_list_entry* e, const char* name) {
  while (e && strcmp(e->name, name)) e = e->next;
  return e;
}

// ---- looking for devices

EXPORT struct udev_enumerate* udev_enumerate_new(struct udev* u) {
  struct udev_enumerate* e = object(sizeof *e);
  if (e) e->of = udev_ref(u);
  return e;
}
// A device has to fit one of the conditions of every kind.
static int want(struct udev_enumerate* e, int kind, int fits) {
  if (!e) return -EINVAL;
  e->asked |= 1u << kind;
  if (fits) e->met |= 1u << kind;
  return 0;
}
EXPORT int udev_enumerate_add_match_subsystem(struct udev_enumerate* e, const char* s) { return want(e, 0, s && !strcmp(s, "input")); }
EXPORT int udev_enumerate_add_match_property(struct udev_enumerate* e, const char* name, const char* value) {
  const char* have = property(name);
  return want(e, 1, have && (!value || !strcmp(have, value) || !strcmp(value, "*")));
}
EXPORT int udev_enumerate_add_match_sysname(struct udev_enumerate* e, const char* s) { return want(e, 2, s && (!strcmp(s, "event31") || !strcmp(s, "event*") || !strcmp(s, "*"))); }
EXPORT int udev_enumerate_add_match_is_initialized(struct udev_enumerate* e) { return e ? 0 : -EINVAL; }
EXPORT int udev_enumerate_scan_devices(struct udev_enumerate* e) {
  if (!e) return -EINVAL;
  e->found.name = e->asked == e->met && hasPad() ? PLACE : NULL;
  return 0;
}
EXPORT struct udev_list_entry* udev_enumerate_get_list_entry(struct udev_enumerate* e) {
  if (e && e->found.name) return &e->found;
  errno = ENODATA;
  return NULL;
}

// ---- a device

static struct udev_device* device(struct udev* u) {
  struct udev_device* d = hasPad() ? object(sizeof *d) : NULL;
  if (d) d->of = udev_ref(u); else errno = ENODEV;
  return d;
}
EXPORT struct udev_device* udev_device_new_from_syspath(struct udev* u, const char* path) {
  if (path && !strcmp(path, PLACE)) return device(u);
  errno = ENODEV;
  return NULL;
}
EXPORT struct udev_device* udev_device_new_from_devnum(struct udev* u, char type, dev_t number) {
  if (type == 'c' && number == makedev(13, 64 + 31)) return device(u);
  errno = ENODEV;
  return NULL;
}
EXPORT const char* udev_device_get_action(struct udev_device* d) { (void)d; return NULL; }  // only news have one
EXPORT const char* udev_device_get_devnode(struct udev_device* d) { return d ? NODE : NULL; }
EXPORT dev_t udev_device_get_devnum(struct udev_device* d) { return d ? makedev(13, 64 + 31) : 0; }
EXPORT const char* udev_device_get_subsystem(struct udev_device* d) { return d ? "input" : NULL; }
EXPORT const char* udev_device_get_devtype(struct udev_device* d) { (void)d; return NULL; }
EXPORT const char* udev_device_get_syspath(struct udev_device* d) { return d ? PLACE : NULL; }
EXPORT const char* udev_device_get_sysname(struct udev_device* d) { return d ? "event31" : NULL; }
EXPORT const char* udev_device_get_property_value(struct udev_device* d, const char* name) { return d && name ? property(name) : NULL; }
EXPORT const char* udev_device_get_sysattr_value(struct udev_device* d, const char* name) { (void)d, (void)name; return NULL; }
EXPORT int udev_device_get_is_initialized(struct udev_device* d) { return d != NULL; }
EXPORT struct udev_device* udev_device_get_parent(struct udev_device* d) { (void)d; return NULL; }
EXPORT struct udev_device* udev_device_get_parent_with_subsystem_devtype(struct udev_device* d, const char* subsystem, const char* type) { (void)d, (void)subsystem, (void)type; return NULL; }

// ---- news about devices: there are none

EXPORT struct udev_monitor* udev_monitor_new_from_netlink(struct udev* u, const char* name) {
  (void)name;
  struct udev_monitor* m = object(sizeof *m);
  if (!m) return NULL;
  m->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (m->fd < 0) { free(m); return NULL; }
  m->of = udev_ref(u);
  return m;
}
EXPORT int udev_monitor_filter_add_match_subsystem_devtype(struct udev_monitor* m, const char* subsystem, const char* type) { (void)subsystem, (void)type; return m ? 0 : -EINVAL; }
EXPORT int udev_monitor_enable_receiving(struct udev_monitor* m) { return m ? 0 : -EINVAL; }
EXPORT int udev_monitor_get_fd(struct udev_monitor* m) { return m ? m->fd : -EINVAL; }
EXPORT struct udev_device* udev_monitor_receive_device(struct udev_monitor* m) { (void)m; errno = EAGAIN; return NULL; }
