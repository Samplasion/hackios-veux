// SPDX-License-Identifier: MIT
//! What a HID device's input reports say, as events for backboardd to post (hid_thread() in ../src/inject.c).
//!
//! The report descriptor is read by the `hidreport` crate, so any layout does: the boot keyboard's six keys, a bit for
//! each key, media keys, mice. A report is compared with the one before it of the same id, and what went down or up
//! is given as key events on its own usage page; relative X, Y and buttons are a pointer's, the wheel a scroll's.
//!
//! Apple's keyboards send F1 to F12 and an Fn key of their own, and leave the pictures on the keys to the host
//! (Linux's hid-apple does the same). They are known by their vendor or by that Fn key (usage 3 on page 0xff, 0xff00 or
//! 0xff01, the three hid-apple knows): there F1 is "brightness down" and so on, and Fn gives F1 itself.

use hidreport::{Field, FieldAttributes, Report, ReportDescriptor, Usage};
use std::collections::{BTreeMap, BTreeSet};

const PAGE_DESKTOP: u16 = 0x01;
const PAGE_KEYBOARD: u16 = 0x07;
const PAGE_BUTTON: u16 = 0x09;
const PAGE_CONSUMER: u16 = 0x0c;
const PAGE_APPLE: u16 = 0xff;
const FN: Key = (PAGE_APPLE, 0x03);
/// Apple's numbers: Bluetooth's and USB's.
const VENDORS_APPLE: [u32; 2] = [0x4c, 0x5ac];

/// A usage page and a usage on it.
type Key = (u16, u16);

pub const HAS_KEYBOARD: u32 = 1;
pub const HAS_CONSUMER: u32 = 2;
pub const HAS_POINTER: u32 = 4;

pub const EVENT_KEY: u32 = 1;
pub const EVENT_POINTER: u32 = 2;
pub const EVENT_SCROLL: u32 = 3;

/// `struct hid_event` in ../src/inject.c.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Event {
    pub kind: u32,
    /// A key: its usage page. A pointer: the buttons down now.
    pub a: u32,
    /// A key: its usage. A pointer: the buttons down before.
    pub b: u32,
    /// A key: 1 down, 0 up. A pointer: to the right. A scroll: the wheel, away from the user.
    pub x: i32,
    /// A pointer: down. A scroll: to the right.
    pub y: i32,
}

pub struct Device {
    descriptor: ReportDescriptor,
    kinds: u32,
    apple: bool,
    /// What each report (by its id) last had down, as the device says it.
    down: BTreeMap<u8, BTreeSet<Key>>,
    /// What each key that is down was posted as: its release has to be the same key's, whatever Fn does meanwhile.
    posted: BTreeMap<Key, Key>,
    buttons: BTreeMap<u8, u32>,
}

fn split(usage: &Usage) -> Key {
    let usage = u32::from(usage);
    match usage {
        0xff00_0003 | 0xff01_0003 => FN,
        _ => ((usage >> 16) as u16, usage as u16),
    }
}

/// A key that is down or not: not a level such as the battery's, nor padding.
fn is_key(key: Key) -> bool {
    match key.0 {
        PAGE_KEYBOARD => key.1 > 3, // 0 nothing, 1 to 3 the keyboard's errors
        PAGE_CONSUMER => key.1 != 0,
        PAGE_DESKTOP => (0x81..=0x83).contains(&key.1), // power down, sleep, wake up
        _ => key == FN,
    }
}

fn apple_key(key: Key, with_fn: bool) -> Key {
    if key.0 != PAGE_KEYBOARD {
        return key;
    }
    let consumer = |usage| (PAGE_CONSUMER, usage);
    let keyboard = |usage| (PAGE_KEYBOARD, usage);
    match (with_fn, key.1) {
        (false, 0x3a) => consumer(0x70),  // F1: brightness down
        (false, 0x3b) => consumer(0x6f),  // F2: brightness up
        (false, 0x3d) => consumer(0x221), // F4: search
        (false, 0x40) => consumer(0xb6),  // F7: previous track
        (false, 0x41) => consumer(0xcd),  // F8: play or pause
        (false, 0x42) => consumer(0xb5),  // F9: next track
        (false, 0x43) => consumer(0xe2),  // F10: mute
        (false, 0x44) => consumer(0xea),  // F11: volume down
        (false, 0x45) => consumer(0xe9),  // F12: volume up
        (true, 0x2a) => keyboard(0x4c),   // backspace: delete forward
        (true, 0x4f) => keyboard(0x4d),   // right: end
        (true, 0x50) => keyboard(0x4a),   // left: home
        (true, 0x51) => keyboard(0x4e),   // down: page down
        (true, 0x52) => keyboard(0x4b),   // up: page up
        _ => key,
    }
}

impl Device {
    pub fn new(vendor: u32, descriptor: &[u8]) -> Option<Device> {
        let descriptor = ReportDescriptor::try_from(descriptor).ok()?;
        let (mut kinds, mut apple, mut x, mut y) = (0, false, false, false);
        let mut see = |key: Key| match key.0 {
            PAGE_KEYBOARD => kinds |= HAS_KEYBOARD,
            PAGE_CONSUMER | PAGE_DESKTOP if is_key(key) => kinds |= HAS_CONSUMER,
            _ => apple |= key == FN,
        };
        for field in descriptor.input_reports().iter().flat_map(|r| r.fields()) {
            match field {
                Field::Variable(v) => {
                    let key = split(&v.usage);
                    if v.bits.len() == 1 || key == FN {
                        see(key);
                    }
                    x |= v.is_relative() && key == (PAGE_DESKTOP, 0x30);
                    y |= v.is_relative() && key == (PAGE_DESKTOP, 0x31);
                }
                Field::Array(a) => a.usages().iter().map(split).for_each(&mut see),
                Field::Constant(_) => {}
            }
        }
        if x && y {
            kinds |= HAS_POINTER;
        }
        // (only beside keys: the same keyboard has a device of vendor data with that usage on page 0xff00)
        apple = (apple || VENDORS_APPLE.contains(&vendor)) && kinds & HAS_KEYBOARD != 0;
        if apple {
            kinds |= HAS_CONSUMER;
        }
        Some(Device { descriptor, kinds, apple, down: BTreeMap::new(), posted: BTreeMap::new(), buttons: BTreeMap::new() })
    }

    pub fn kinds(&self) -> u32 {
        self.kinds
    }

    /// The events of one input report (its first byte the report id, if the descriptor has ids).
    pub fn report(&mut self, bytes: &[u8]) -> Vec<Event> {
        let mut events = Vec::new();
        if bytes.is_empty() {
            return events; // (find_input_report() panics)
        }
        let Some(report) = self.descriptor.find_input_report(bytes) else { return events };
        let id = report.report_id().as_ref().map_or(0, u8::from);
        let mut down = BTreeSet::new();
        let (mut x, mut y, mut wheel, mut pan) = (0, 0, 0, 0);
        let (mut buttons, mut pointer) = (0u32, false);

        for field in report.fields() {
            match field {
                Field::Variable(v) => {
                    let Ok(value) = v.extract(bytes) else { continue };
                    let value = i32::from(value);
                    match split(&v.usage) {
                        (PAGE_DESKTOP, 0x30) if v.is_relative() => (x, pointer) = (value, true),
                        (PAGE_DESKTOP, 0x31) if v.is_relative() => (y, pointer) = (value, true),
                        (PAGE_DESKTOP, 0x38) if v.is_relative() => wheel = value,
                        (PAGE_CONSUMER, 0x238) if v.is_relative() => pan = value,
                        (PAGE_BUTTON, n @ 1..=32) => {
                            pointer = true;
                            if value != 0 {
                                buttons |= 1 << (n - 1);
                            }
                        }
                        key if (v.bits.len() == 1 || key == FN) && value != 0 && is_key(key) => {
                            down.insert(key);
                        }
                        _ => {}
                    }
                }
                Field::Array(a) => {
                    let Ok(values) = a.extract(bytes) else { continue };
                    let first = i32::from(a.logical_minimum);
                    for value in values {
                        let index = i64::from(i32::from(value)) - i64::from(first);
                        let Some(usage) = usize::try_from(index).ok().and_then(|i| a.usages().get(i)) else { continue };
                        let key = split(usage);
                        if key == (PAGE_KEYBOARD, 1) {
                            return Vec::new(); // too many keys at once to tell which: the keys stay as they were
                        }
                        if is_key(key) {
                            down.insert(key);
                        }
                    }
                }
                Field::Constant(_) => {}
            }
        }

        let before = self.down.insert(id, down.clone()).unwrap_or_default();
        for key in before.difference(&down) {
            self.release(*key, &mut events);
        }
        // (the modifiers first: a letter that comes with its shift in one report is a capital)
        let with_fn = self.down.values().any(|d| d.contains(&FN));
        let mut pressed: Vec<Key> = down.difference(&before).copied().collect();
        pressed.sort_by_key(|key| !(0xe0..=0xe7).contains(&key.1) || key.0 != PAGE_KEYBOARD);
        for key in pressed {
            if key == FN || self.posted.contains_key(&key) {
                continue;
            }
            let posted = if self.apple { apple_key(key, with_fn) } else { key };
            self.posted.insert(key, posted);
            events.push(Event { kind: EVENT_KEY, a: posted.0.into(), b: posted.1.into(), x: 1, y: 0 });
        }

        if pointer && self.kinds & HAS_POINTER != 0 {
            let old = self.buttons.insert(id, buttons).unwrap_or(0);
            if x != 0 || y != 0 || buttons != old {
                events.push(Event { kind: EVENT_POINTER, a: buttons, b: old, x, y });
            }
        }
        if wheel != 0 || pan != 0 {
            events.push(Event { kind: EVENT_SCROLL, a: 0, b: 0, x: wheel, y: pan });
        }
        events
    }

    fn release(&mut self, key: Key, events: &mut Vec<Event>) {
        if let Some(posted) = self.posted.remove(&key) {
            events.push(Event { kind: EVENT_KEY, a: posted.0.into(), b: posted.1.into(), x: 0, y: 0 });
        }
    }

    /// The device goes: everything it still holds, let go.
    pub fn release_all(&mut self) -> Vec<Event> {
        let mut events = Vec::new();
        for key in self.posted.keys().copied().collect::<Vec<_>>() {
            self.release(key, &mut events);
        }
        for (_, old) in std::mem::take(&mut self.buttons) {
            if old != 0 {
                events.push(Event { kind: EVENT_POINTER, a: 0, b: old, x: 0, y: 0 });
            }
        }
        self.down.clear();
        events
    }
}

// ---- for ../src/inject.c ----

unsafe fn bytes<'a>(data: *const u8, length: usize) -> &'a [u8] {
    if data.is_null() || length == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(data, length)
    }
}

/// What a device across the radio sends must not end backboardd: a panic is no events.
fn guarded<T>(otherwise: T, work: impl FnOnce() -> T) -> T {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(work)).unwrap_or(otherwise)
}

type Post = extern "C" fn(context: *mut std::ffi::c_void, event: *const Event);

/// A device of its report descriptor, or NULL if that cannot be read.
///
/// # Safety
/// `data` is `length` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn hakios_hid_new(vendor: u32, data: *const u8, length: usize) -> *mut Device {
    guarded(None, || Device::new(vendor, bytes(data, length))).map_or(std::ptr::null_mut(), |d| Box::into_raw(Box::new(d)))
}

/// # Safety
/// `device` came from hakios_hid_new() and is not freed.
#[no_mangle]
pub unsafe extern "C" fn hakios_hid_kinds(device: *const Device) -> u32 {
    (*device).kinds()
}

/// # Safety
/// `device` as above; `data` is `length` readable bytes; `post` takes `context`.
#[no_mangle]
pub unsafe extern "C" fn hakios_hid_report(device: *mut Device, data: *const u8, length: usize, post: Post, context: *mut std::ffi::c_void) {
    let device = &mut *device;
    guarded(Vec::new(), || device.report(bytes(data, length))).iter().for_each(|event| post(context, event));
}

/// Lets go of what is held, and frees the device.
///
/// # Safety
/// As above; `device` is not used again.
#[no_mangle]
pub unsafe extern "C" fn hakios_hid_free(device: *mut Device, post: Post, context: *mut std::ffi::c_void) {
    Box::from_raw(device).release_all().iter().for_each(|event| post(context, event));
}

#[cfg(test)]
mod tests {
    use super::*;

    fn key(page: u16, usage: u16, down: i32) -> Event {
        Event { kind: EVENT_KEY, a: page.into(), b: usage.into(), x: down, y: 0 }
    }

    /// Modifiers, a reserved byte, six keys; then a bit of padding and, with `apple`, the Fn key. Report id 1.
    fn boot_keyboard(apple: bool) -> Device {
        let mut d = vec![
            0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
            0x95, 0x08, 0x81, 0x02, 0x75, 0x08, 0x95, 0x01, 0x81, 0x01, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x15, 0x00, 0x26, 0xff, 0x00,
            0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
        ];
        if apple {
            d.extend([0x05, 0xff, 0x09, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95, 0x07, 0x81, 0x01]);
        }
        d.push(0xc0);
        Device::new(0, &d).unwrap()
    }

    #[test]
    fn boot_keys() {
        let mut d = boot_keyboard(false);
        assert_eq!(d.kinds(), HAS_KEYBOARD);
        assert_eq!(d.report(&[1, 2, 0, 4, 0, 0, 0, 0, 0]), [key(7, 0xe1, 1), key(7, 4, 1)]);
        assert_eq!(d.report(&[1, 2, 0, 4, 0, 0, 0, 0, 0]), []);
        assert_eq!(d.report(&[1, 2, 0, 1, 1, 1, 1, 1, 1]), []); // roll over
        assert_eq!(d.report(&[1, 0, 0, 5, 4, 0, 0, 0, 0]), [key(7, 0xe1, 0), key(7, 5, 1)]);
        assert_eq!(d.report(&[9, 0, 0]), []); // no such report
        assert_eq!(d.report(&[]), []);
        assert_eq!(d.release_all(), [key(7, 4, 0), key(7, 5, 0)]);
        assert_eq!(d.report(&[1, 0, 0, 0x3a, 0, 0, 0, 0, 0]), [key(7, 0x3a, 1)]); // F1 is F1
    }

    #[test]
    fn apple_function_row() {
        let mut d = boot_keyboard(true);
        assert_eq!(d.kinds(), HAS_KEYBOARD | HAS_CONSUMER);
        assert_eq!(d.report(&[1, 0, 0, 0x41, 0, 0, 0, 0, 0, 0]), [key(0x0c, 0xcd, 1)]);
        // Fn pressed while it is held: the key let go is still play/pause
        assert_eq!(d.report(&[1, 0, 0, 0x41, 0, 0, 0, 0, 0, 1]), []);
        assert_eq!(d.report(&[1, 0, 0, 0, 0, 0, 0, 0, 0, 1]), [key(0x0c, 0xcd, 0)]);
        assert_eq!(d.report(&[1, 0, 0, 0x41, 0, 0, 0, 0, 0, 1]), [key(7, 0x41, 1)]);
        assert_eq!(d.report(&[1, 0, 0, 0, 0, 0, 0, 0, 0, 0]), [key(7, 0x41, 0)]);
    }

    #[test]
    fn apple_by_its_vendor_or_another_page() {
        let d = [
            0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x01,
            0x81, 0x00, 0x06, 0x00, 0xff, 0x09, 0x03, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xc0,
        ];
        let mut with_fn = Device::new(0, &d).unwrap();
        assert_eq!(with_fn.report(&[0x3a, 0]), [key(0x0c, 0x70, 1)]);
        assert_eq!(with_fn.report(&[0, 1]), [key(0x0c, 0x70, 0)]);
        assert_eq!(with_fn.report(&[0x2a, 1]), [key(7, 0x4c, 1)]);
        let mut without = d[..23].to_vec();
        without.push(0xc0);
        assert_eq!(Device::new(0x4c, &without).unwrap().report(&[0x3a]), [key(0x0c, 0x70, 1)]);
        assert_eq!(Device::new(0x46d, &without).unwrap().report(&[0x3a]), [key(7, 0x3a, 1)]);
    }

    #[test]
    fn apples_magic_keyboard() {
        // two of the devices bluetoothd makes of one (0x4c/0x267; run 182236): the keys, and vendor data
        let keys = "05010906a1018501050719e029e71500250175019508810295017508810195057501050819012905910295017503910195067508150026ff00\
                    0507190029ff8100050c7501950109b815002501810205ff0903750795018102c0050c0901a1018552150025017501950109cd810209b38102\
                    09b4810209b5810209b68102810181018101850915002501750895010601ff090bb10275089502b101c00600ff0906a1010600ff0906150026\
                    ff0075089540853f8122c0";
        let data = "0600ff0903a1010600ff0903150026ff0085c0966b0075088102c0";
        let bytes = |hex: &str| -> Vec<u8> { (0..hex.len() / 2).map(|i| u8::from_str_radix(&hex[2 * i..2 * i + 2], 16).unwrap()).collect() };
        let mut keys = Device::new(0x4c, &bytes(keys)).unwrap();
        assert_eq!(keys.kinds(), HAS_KEYBOARD | HAS_CONSUMER);
        assert_eq!(keys.report(&[1, 8, 0, 0x0b, 0, 0, 0, 0, 0, 0]), [key(7, 0xe3, 1), key(7, 0x0b, 1)]);
        assert_eq!(keys.report(&[1, 0, 0, 0, 0, 0, 0, 0, 0, 2]), [key(7, 0x0b, 0), key(7, 0xe3, 0)]);
        assert_eq!(keys.report(&[1, 0, 0, 0x2a, 0, 0, 0, 0, 0, 2]), [key(7, 0x4c, 1)]);
        assert_eq!(Device::new(0x4c, &bytes(data)).unwrap().kinds(), 0);
    }

    #[test]
    fn a_bit_for_each_key_without_ids() {
        let d = [
            0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0x00, 0x29, 0x1f, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x20,
            0x81, 0x02, 0xc0,
        ];
        let mut d = Device::new(0, &d).unwrap();
        assert_eq!(d.report(&[0x30, 0, 0, 0x80]), [key(7, 4, 1), key(7, 5, 1), key(7, 0x1f, 1)]);
        assert_eq!(d.report(&[0x20, 0, 0, 0]), [key(7, 4, 0), key(7, 0x1f, 0)]);
    }

    #[test]
    fn media_keys() {
        let d = [
            0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x03, 0x19, 0x00, 0x2a, 0x9c, 0x02, 0x15, 0x00, 0x26, 0x9c, 0x02, 0x75, 0x10,
            0x95, 0x01, 0x81, 0x00, 0xc0,
        ];
        let mut d = Device::new(0, &d).unwrap();
        assert_eq!(d.kinds(), HAS_CONSUMER);
        assert_eq!(d.report(&[3, 0xcd, 0]), [key(0x0c, 0xcd, 1)]);
        assert_eq!(d.report(&[3, 0, 0]), [key(0x0c, 0xcd, 0)]);
    }

    #[test]
    fn mouse() {
        let d = [
            0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
            0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38,
            0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06, 0xc0, 0xc0,
        ];
        let mut d = Device::new(0, &d).unwrap();
        assert_eq!(d.kinds(), HAS_POINTER);
        assert_eq!(d.report(&[1, 5, 0xfe, 0]), [Event { kind: EVENT_POINTER, a: 1, b: 0, x: 5, y: -2 }]);
        assert_eq!(d.report(&[1, 0, 0, 0xff]), [Event { kind: EVENT_SCROLL, a: 0, b: 0, x: -1, y: 0 }]);
        assert_eq!(d.release_all(), [Event { kind: EVENT_POINTER, a: 0, b: 1, x: 0, y: 0 }]);
    }

    #[test]
    fn not_a_descriptor() {
        assert!(Device::new(0, &[0x81]).is_none() || Device::new(0, &[0x81]).unwrap().kinds() == 0);
    }
}
