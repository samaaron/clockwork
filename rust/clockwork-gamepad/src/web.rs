// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! The browser's pads.
//!
//! The Gamepad API exists only on a page's main thread, so on the web the
//! reading is done by the client (`js/lib/gamepad_manager.js`): on each look
//! it tells every pad the browser lists here, as it is now. Everything else is
//! this crate's, as it is natively: the pads and their handles ([`Pads`]),
//! which of them a listener hears ([`Registry`]), and the packets that say so
//! (`schema`). So what a page sends is what a native host sends, to the byte,
//! and a pad that leaves a page lets go of what it held as one that leaves a
//! machine does.
//!
//! Not behind the wasm target: the tests run it with no browser. `wasm.rs`
//! puts it across to the page.

use crate::io::{Answer, Names, Out, Registry, Told};
use crate::pads::Pads;
use crate::schema::{decode_out, encode_devices};
use clockwork_osc::Refusal;

/// A pad as the browser lists it in a slot: what tells it from the next pad
/// to be given the slot.
struct Listed {
    id: String,
    standard: bool,
    buttons: usize,
    axes: usize,
}

/// What there is to send on.
#[derive(Debug, PartialEq)]
pub enum Packet {
    /// A `/clockwork/gamepad/in/*` event.
    Event(Vec<u8>),
    /// `/clockwork/gamepad/devices`: the pads there are now.
    Devices(Vec<u8>),
    /// An answer for whoever asked (`/clockwork/gamepad/devices.reply`).
    Reply(Vec<u8>),
    /// A verb for the pads themselves (a rumble, its stop), as it came: the
    /// page does it, since the actuator is the browser's.
    ForPads(Vec<u8>),
}

/// The pads a page has, by the browser's index for each.
#[derive(Default)]
pub struct BrowserPads {
    pads: Pads<u32, Listed>,
    registry: Registry,
    /// The pads told in the look under way.
    seen: Vec<u32>,
    /// What the pads have said since the last packets were taken.
    said: Vec<Out>,
}

impl BrowserPads {
    pub fn new() -> Self {
        Self::default()
    }

    /// One pad the browser lists, as it is at `when`: its `Gamepad.id`,
    /// whether its mapping is "standard", each button's `pressed` and `value`,
    /// and its axes. A pad not seen before arrives; one in a slot another pad
    /// had, or whose shape has changed, takes the slot from a pad that has
    /// left.
    #[allow(clippy::too_many_arguments)]
    pub fn pad(&mut self, index: u32, id: &str, standard: bool, pressed: &[u8], values: &[f64], axes: &[f64], when: u64) {
        let buttons = pressed.len().min(values.len());
        let another = |was: &Listed| was.id != id || was.standard != standard || was.buttons != buttons || was.axes != axes.len();
        if self.pads.data(&index).is_some_and(another) {
            self.pads.disconnect(&index, when, &mut self.said);
        }
        if !self.pads.contains(&index) {
            // A standard pad's elements are the W3C tables'; any other pad's are numbered as they come.
            let names = if standard { Names::Standard } else { Names::Numbered };
            let listed = Listed { id: id.to_string(), standard, buttons, axes: axes.len() };
            self.pads.connect_as(index, &product_name(id), names, listed, &mut self.said);
        }
        self.pads.read(&index, || when, &mut self.said, |_, readings| {
            for i in 0..buttons {
                readings.button(i, pressed[i] != 0, values[i] as f32);
            }
            for (i, &value) in axes.iter().enumerate() {
                // A standard pad's stick Y is down-positive in a browser; here up is positive.
                let value = if standard && (i == 1 || i == 3) { -value } else { value };
                readings.axis(i, value as f32);
            }
        });
        if !self.seen.contains(&index) {
            self.seen.push(index);
        }
    }

    /// The look is over: every pad not told in it has left, at `when`. What
    /// there is to send comes back, in the order it happened.
    pub fn end(&mut self, when: u64) -> Vec<Packet> {
        let gone: Vec<u32> = self.pads.keys().copied().filter(|index| !self.seen.contains(index)).collect();
        for index in gone {
            self.pads.disconnect(&index, when, &mut self.said);
        }
        self.seen.clear();
        let said = std::mem::take(&mut self.said);
        said.iter().filter_map(|out| self.packet(out)).collect()
    }

    fn packet(&mut self, out: &Out) -> Option<Packet> {
        match self.registry.told(out) {
            Told::Event => {
                let mut bytes = vec![0; out.room()?];
                let wrote = out.write(&mut bytes)?.ok()?.len();
                bytes.truncate(wrote);
                Some(Packet::Event(bytes))
            }
            Told::Devices => Some(Packet::Devices(self.devices())),
            Told::Nothing => None,
        }
    }

    /// A verb a client sent, as its OSC bytes: what it comes to, or why it is
    /// refused. Read by the reader every host reads a verb with (`decode_out`)
    /// and answered by the rule every host answers by ([`Registry::answer`]),
    /// so a page takes and refuses what a native engine does, in its words.
    pub fn verb(&mut self, osc: &[u8]) -> Result<Option<Packet>, Refusal> {
        Ok(match self.registry.answer(decode_out(osc)?) {
            Answer::Reply(reply) => Some(Packet::Reply(reply)),
            Answer::Devices(devices) => Some(Packet::Devices(devices)),
            Answer::ForPads(_) => Some(Packet::ForPads(osc.to_vec())),
            Answer::Nothing => None,
        })
    }

    /// `/clockwork/gamepad/devices`: the pads there are now, as a push.
    pub fn devices(&self) -> Vec<u8> {
        // a handle has no NUL in it (clockwork_osc::normalize), so it is always written
        encode_devices(&self.registry.snapshot()).unwrap_or_default()
    }

    /// Each pad's handle and whether it is heard, in the order they arrived.
    pub fn rows(&self) -> Vec<(String, bool)> {
        self.registry.snapshot()
    }

    /// The browser's indexes of the pads a client means by `pad` (`"*"`: all).
    pub fn named(&self, pad: &str) -> Vec<u32> {
        self.pads.named(pad).copied().collect()
    }

    /// The handle of the pad in the browser's slot `index`.
    pub fn handle(&self, index: u32) -> Option<&str> {
        self.pads.handle(&index)
    }

    pub fn is_empty(&self) -> bool {
        self.pads.is_empty()
    }
}

/// The packets as one run of bytes for the page to take apart: each is a byte
/// for its kind (0 an event, 1 the devices, 2 an answer for whoever asked, 3 a
/// verb for the pads themselves), its length in four bytes, low byte first,
/// then its bytes. None when there is nothing to send, which is
/// most looks.
pub fn framed(packets: &[Packet]) -> Option<Vec<u8>> {
    if packets.is_empty() {
        return None;
    }
    let mut bytes = Vec::new();
    for packet in packets {
        let (kind, body) = match packet {
            Packet::Event(body) => (0u8, body),
            Packet::Devices(body) => (1u8, body),
            Packet::Reply(body) => (2u8, body),
            Packet::ForPads(body) => (3u8, body),
        };
        bytes.push(kind);
        bytes.extend_from_slice(&(body.len() as u32).to_le_bytes());
        bytes.extend_from_slice(body);
    }
    Some(bytes)
}

/// A verb refused, for the page: framed as a packet is, of kind 4, its bytes
/// the reason in the words every host uses ([`Refusal::reason`]).
pub fn framed_refusal(refusal: Refusal) -> Vec<u8> {
    let reason = refusal.reason().to_bytes();
    let mut bytes = vec![4u8];
    bytes.extend_from_slice(&(reason.len() as u32).to_le_bytes());
    bytes.extend_from_slice(reason);
    bytes
}

/// The product's name out of a browser's id for a pad, as a native host's
/// controller library reports it. Chrome and Edge add
/// "(STANDARD GAMEPAD Vendor: 045e Product: 0b13)" or "(XInput STANDARD
/// GAMEPAD)" after it, Safari on an Apple system adds " Extended Gamepad"
/// (the profile it reads the pad by), and Firefox and Safari elsewhere put
/// the vendor and product before it ("045e-0b13-"). Named from the id as it
/// comes, the same pad's handle would be a different address on web and
/// native, and in each browser, and a long one. An id with nothing else in
/// it is kept as it came.
pub fn product_name(id: &str) -> String {
    let mut name = id.trim_end();
    // what a browser adds after the name: a last pair of brackets saying the mapping or the vendor
    if let (true, Some(open)) = (name.ends_with(')'), name.rfind('(')) {
        let inside = name[open + 1..name.len() - 1].to_ascii_lowercase();
        if !inside.contains(')') && (inside.contains("standard gamepad") || inside.contains("vendor:")) {
            name = name[..open].trim_end();
        }
    } else if let Some(before) = name.strip_suffix(" Extended Gamepad") {
        name = before.trim_end();
    }
    // what a browser puts before it: the vendor and the product, each up to four hex digits
    let mut rest = name;
    for _ in 0..2 {
        let digits = rest.bytes().take_while(u8::is_ascii_hexdigit).count();
        if !(1..=4).contains(&digits) || rest.as_bytes().get(digits) != Some(&b'-') {
            rest = name; // not both: nothing was put before it
            break;
        }
        rest = &rest[digits + 1..];
    }
    let name = rest.trim();
    if name.is_empty() { id.to_string() } else { name.to_string() }
}

#[cfg(test)]
mod tests {
    use super::*;
    use clockwork_osc::clockwork_sys;
    use clockwork_osc::wire::{Arg, Message};

    const XBOX: &str = "Xbox Wireless Controller (Vendor: 045e)";
    const BUTTON: &str = clockwork_sys!("gamepad/in/button");
    const AXIS: &str = clockwork_sys!("gamepad/in/axis");

    /// A pad in the W3C "standard" mapping, all at rest: 17 buttons and 4 axes.
    struct Pad {
        id: &'static str,
        standard: bool,
        pressed: Vec<u8>,
        values: Vec<f64>,
        axes: Vec<f64>,
    }

    impl Pad {
        fn new(id: &'static str) -> Pad {
            Pad { id, standard: true, pressed: vec![0; 17], values: vec![0.0; 17], axes: vec![0.0; 4] }
        }
        fn press(&mut self, button: usize, down: bool) {
            self.pressed[button] = down as u8;
            self.values[button] = down as u8 as f64;
        }
    }

    /// One look at the pads the browser lists, each in its slot.
    fn look(pads: &mut BrowserPads, listed: &[(u32, &Pad)], when: u64) -> Vec<Packet> {
        for (index, pad) in listed {
            pads.pad(*index, pad.id, pad.standard, &pad.pressed, &pad.values, &pad.axes, when);
        }
        pads.end(when)
    }

    /// A client mutes or unmutes a pad: the verb, as it sends it.
    fn enable(pads: &mut BrowserPads, pad: &str, enabled: bool) -> Option<Packet> {
        let mut buf = [0u8; 256];
        let verb = clockwork_osc::wire::message(&mut buf, clockwork_sys!("gamepad/enable"), |w| w.str(pad)?.int(enabled as i32).map(drop)).unwrap();
        pads.verb(verb).expect("a mute is a verb")
    }
    /// What the pads are, as the answer to being asked.
    fn devices_reply(pads: &BrowserPads) -> Vec<u8> {
        crate::schema::encode_devices_reply(&pads.rows()).unwrap()
    }

    fn events(packets: &[Packet]) -> Vec<&[u8]> {
        packets.iter().filter_map(|p| if let Packet::Event(bytes) = p { Some(bytes.as_slice()) } else { None }).collect()
    }
    fn pushes(packets: &[Packet]) -> Vec<&[u8]> {
        packets.iter().filter_map(|p| if let Packet::Devices(bytes) = p { Some(bytes.as_slice()) } else { None }).collect()
    }
    fn address(bytes: &[u8]) -> &str {
        Message::parse(bytes).unwrap().address()
    }
    fn args(bytes: &[u8]) -> Vec<Arg<'_>> {
        Message::parse(bytes).unwrap().args().collect()
    }

    #[test]
    fn a_pad_is_named_for_its_product_with_what_the_browser_adds_left_off() {
        for (id, name) in [
            ("Xbox Wireless Controller (STANDARD GAMEPAD Vendor: 045e Product: 0b13)", "Xbox Wireless Controller"), // Chrome, Edge
            ("Xbox 360 Controller (XInput STANDARD GAMEPAD)", "Xbox 360 Controller"),                              // Chrome on Windows
            ("045e-0b13-Xbox Wireless Controller", "Xbox Wireless Controller"),                                    // Firefox
            ("Controller (STANDARD GAMEPAD)", "Controller"),                                                       // Safari: no product given
            ("Unknown Gamepad (Vendor: 2dc8 Product: 6006)", "Unknown Gamepad"),
            ("8BitDo Pro 2", "8BitDo Pro 2"),
            ("(STANDARD GAMEPAD)", "(STANDARD GAMEPAD)"), // nothing left: the id as it came
            ("Pad (Mark 2)", "Pad (Mark 2)"),             // brackets that are the product's own
            ("045e-Xbox", "045e-Xbox"),                   // one number is not a vendor and a product
            ("dead-beef-cafe", "cafe"),
            ("045e-0b13-Xbox Wireless Controller (STANDARD GAMEPAD)", "Xbox Wireless Controller"),
            ("Xbox Wireless Controller Extended Gamepad", "Xbox Wireless Controller"), // Safari on a Mac
            ("Extended Gamepad", "Extended Gamepad"),                                  // nothing before it: the id as it came
            ("Pad Extended", "Pad Extended"),
        ] {
            assert_eq!(product_name(id), name, "{id}");
        }
    }

    #[test]
    fn one_pad_has_one_handle_whichever_browser_names_it() {
        // One Bluetooth pad, whose own name ends in a space, as Chrome and as Safari on a Mac each gave its id. A
        // native host calls it xbox_bluetooth_gamepad.
        for id in ["Xbox Bluetooth Gamepad  (STANDARD GAMEPAD)", "Xbox Bluetooth Gamepad  Extended Gamepad"] {
            let mut pads = BrowserPads::new();
            look(&mut pads, &[(0, &Pad::new(id))], 1);
            assert_eq!(pads.rows(), [("xbox_bluetooth_gamepad".to_string(), true)], "{id}");
        }
    }

    #[test]
    fn a_pads_handle_is_its_products_name_the_same_address_as_natively() {
        let mut pads = BrowserPads::new();
        let packets = look(&mut pads, &[(0, &Pad::new(XBOX))], 1);
        assert_eq!(pads.rows(), [("xbox_wireless_controller".to_string(), true)]);
        assert_eq!(pads.handle(0), Some("xbox_wireless_controller"));
        // its arriving is told as the devices, in the native wire form, enabled by default
        assert_eq!(packets.len(), 1);
        let devices = pushes(&packets)[0];
        assert_eq!(address(devices), clockwork_sys!("gamepad/devices"));
        assert_eq!(args(devices), [Arg::Int(1), Arg::Str("xbox_wireless_controller"), Arg::Int(1)]);
        assert_eq!(address(&devices_reply(&pads)), clockwork_sys!("gamepad/devices.reply"));
        assert_eq!(args(&devices_reply(&pads)), args(devices));
        assert_eq!(pads.devices(), devices);
    }

    #[test]
    fn a_press_is_one_event_holding_it_is_none_and_a_release_is_one_more() {
        let mut pads = BrowserPads::new();
        let mut pad = Pad::new(XBOX);
        look(&mut pads, &[(0, &pad)], 1);
        assert_eq!(look(&mut pads, &[(0, &pad)], 2), [], "a pad at rest said something");

        pad.press(0, true);
        let down = look(&mut pads, &[(0, &pad)], 77);
        assert_eq!(look(&mut pads, &[(0, &pad)], 78), [], "a held button was told again");
        assert_eq!(down.len(), 1);
        let down = events(&down)[0];
        assert_eq!(address(down), BUTTON);
        // pad, button, pressed, value, the edge (a press), and the moment it was seen
        assert_eq!(
            args(down),
            [Arg::Str("xbox_wireless_controller"), Arg::Str("south"), Arg::Int(1), Arg::Float(1.0), Arg::Int(1), Arg::TimeTag(clockwork_osc::Timetag::from_ntp(77))]
        );

        pad.press(0, false);
        let up = look(&mut pads, &[(0, &pad)], 79);
        assert_eq!(args(events(&up)[0])[2..5], [Arg::Int(0), Arg::Float(0.0), Arg::Int(-1)]);

        // a trigger moving with the browser saying it is not pressed: a change, not an edge
        pad.values[7] = 1.0;
        let sweep = look(&mut pads, &[(0, &pad)], 80);
        assert_eq!(args(events(&sweep)[0])[1..5], [Arg::Str("right_trigger"), Arg::Int(0), Arg::Float(1.0), Arg::Int(0)]);
    }

    #[test]
    fn a_standard_pads_sticks_are_up_positive_and_a_twitch_is_nothing() {
        let mut pads = BrowserPads::new();
        let mut pad = Pad::new(XBOX);
        look(&mut pads, &[(0, &pad)], 1);
        pad.axes[0] = 0.01; // inside the deadzone
        assert_eq!(look(&mut pads, &[(0, &pad)], 2), []);

        pad.axes[0] = 1.0; // right
        pad.axes[1] = 1.0; // down, as a browser says it
        let moved = look(&mut pads, &[(0, &pad)], 3);
        let moved = events(&moved);
        assert_eq!(moved.len(), 2);
        assert_eq!(address(moved[0]), AXIS);
        assert_eq!(args(moved[0])[1..3], [Arg::Str("left_x"), Arg::Float(1.0)]);
        assert_eq!(args(moved[1])[1..3], [Arg::Str("left_y"), Arg::Float(-1.0)], "down is negative here");
    }

    #[test]
    fn a_pad_in_no_known_mapping_is_numbered_and_read_as_it_comes() {
        let mut pads = BrowserPads::new();
        let mut stick = Pad::new("Some Flight Stick");
        stick.standard = false;
        stick.axes = vec![0.0; 6];
        look(&mut pads, &[(0, &stick)], 1);
        stick.press(0, true);
        stick.axes[1] = 1.0;
        stick.axes[5] = -1.0;
        let said = look(&mut pads, &[(0, &stick)], 2);
        let said = events(&said);
        assert_eq!(args(said[0])[1], Arg::Str("button_0"));
        assert_eq!(args(said[1])[1..3], [Arg::Str("axis_1"), Arg::Float(1.0)], "not flipped: its axes mean what it says");
        assert_eq!(args(said[2])[1..3], [Arg::Str("axis_5"), Arg::Float(-1.0)]);

        // a standard pad with more axes than the standard's four: the extra ones are numbered
        let mut wide = Pad::new("Wide Pad");
        wide.axes = vec![0.0; 6];
        look(&mut pads, &[(0, &stick), (1, &wide)], 3);
        wide.axes[4] = 1.0;
        let said = look(&mut pads, &[(0, &stick), (1, &wide)], 4);
        assert_eq!(args(events(&said)[0])[1], Arg::Str("axis_4"), "never dpad_x, which only a native pad has");
    }

    #[test]
    fn a_muted_pad_is_followed_but_not_heard_and_the_mute_shows_in_the_devices() {
        let mut pads = BrowserPads::new();
        let mut pad = Pad::new(XBOX);
        look(&mut pads, &[(0, &pad)], 1);

        let muted = enable(&mut pads, "xbox_wireless_controller", false).expect("the mute is told");
        let Packet::Devices(devices) = &muted else { panic!("{muted:?}") };
        assert_eq!(args(devices), [Arg::Int(1), Arg::Str("xbox_wireless_controller"), Arg::Int(0)]);
        assert_eq!(enable(&mut pads, "xbox_wireless_controller", false), None, "muted already: nothing to tell");
        assert_eq!(enable(&mut pads, "no_such_pad", false), None);

        pad.press(0, true);
        assert_eq!(look(&mut pads, &[(0, &pad)], 2), [], "a muted pad was heard");
        // unmuting replays nothing of what happened while it was muted
        assert!(enable(&mut pads, "xbox_wireless_controller", true).is_some());
        assert_eq!(look(&mut pads, &[(0, &pad)], 3), []);
        pad.press(0, false);
        assert_eq!(events(&look(&mut pads, &[(0, &pad)], 4)).len(), 1);
    }

    #[test]
    fn every_pad_muted_mutes_those_that_arrive_later_too() {
        let mut pads = BrowserPads::new();
        let (one, two) = (Pad::new(XBOX), Pad::new("Second Pad"));
        look(&mut pads, &[(0, &one)], 1);
        assert!(enable(&mut pads, "*", false).is_some());
        look(&mut pads, &[(0, &one), (1, &two)], 2);
        assert_eq!(pads.rows().iter().map(|r| r.1).collect::<Vec<_>>(), [false, false]);
    }

    #[test]
    fn arriving_and_leaving_are_each_told_once_and_a_look_that_finds_no_change_tells_nothing() {
        let mut pads = BrowserPads::new();
        let (one, two) = (Pad::new(XBOX), Pad::new("Second Pad"));
        look(&mut pads, &[(0, &one)], 1);

        let arrived = look(&mut pads, &[(0, &one), (1, &two)], 2);
        assert_eq!(arrived.len(), 1);
        assert_eq!(args(pushes(&arrived)[0])[0], Arg::Int(2));
        assert_eq!(look(&mut pads, &[(0, &one), (1, &two)], 3), [], "nothing changed");
        assert_eq!(pads.named("*"), [0, 1]);
        assert_eq!(pads.named("second_pad"), [1]);

        let left = look(&mut pads, &[(0, &one)], 4);
        assert_eq!(left.len(), 1);
        assert_eq!(args(pushes(&left)[0]), [Arg::Int(1), Arg::Str("xbox_wireless_controller"), Arg::Int(1)]);
        assert!(!pads.is_empty());
        look(&mut pads, &[], 5);
        assert!(pads.is_empty());
    }

    #[test]
    fn two_pads_with_one_name_get_handles_of_their_own() {
        let mut pads = BrowserPads::new();
        let (one, two) = (Pad::new(XBOX), Pad::new(XBOX));
        look(&mut pads, &[(0, &one), (1, &two)], 1);
        let handles: Vec<String> = pads.rows().into_iter().map(|r| r.0).collect();
        assert_eq!(handles, ["xbox_wireless_controller", "xbox_wireless_controller_2"]);
    }

    #[test]
    fn a_pad_that_leaves_lets_go_of_what_it_held_before_the_devices_say_it_has_gone() {
        let mut pads = BrowserPads::new();
        let mut pad = Pad::new(XBOX);
        look(&mut pads, &[(0, &pad)], 1);
        pad.press(0, true);
        pad.axes[2] = 1.0;
        look(&mut pads, &[(0, &pad)], 2);

        let left = look(&mut pads, &[], 9);
        assert_eq!(left.len(), 3);
        let Packet::Event(up) = &left[0] else { panic!("{left:?}") };
        assert_eq!(args(up)[1..5], [Arg::Str("south"), Arg::Int(0), Arg::Float(0.0), Arg::Int(-1)], "the held button is released");
        assert_eq!(args(up)[5], Arg::TimeTag(clockwork_osc::Timetag::from_ntp(9)));
        let Packet::Event(centre) = &left[1] else { panic!("{left:?}") };
        assert_eq!(args(centre)[1..3], [Arg::Str("right_x"), Arg::Float(0.0)], "the stick is back at its centre");
        let Packet::Devices(devices) = &left[2] else { panic!("{left:?}") };
        assert_eq!(args(devices), [Arg::Int(0)]);
    }

    #[test]
    fn a_slot_given_to_another_pad_is_the_first_pad_leaving_and_the_second_arriving() {
        let mut pads = BrowserPads::new();
        let mut first = Pad::new(XBOX);
        look(&mut pads, &[(0, &first)], 1);
        first.press(0, true);
        look(&mut pads, &[(0, &first)], 2);

        // the browser now lists another pad in the same slot, with a button of its own down
        let mut second = Pad::new("DualSense Wireless Controller");
        second.press(1, true);
        let swapped = look(&mut pads, &[(0, &second)], 3);
        let said: Vec<String> = swapped
            .iter()
            .map(|p| match p {
                Packet::Event(bytes) => format!("{} {:?} {:?}", address(bytes), args(bytes)[0], args(bytes)[1..5].to_vec()),
                Packet::Devices(bytes) => format!("devices {:?}", args(bytes)),
                other => format!("{other:?}"),
            })
            .collect();
        assert_eq!(swapped.len(), 4, "{said:#?}");
        let Packet::Event(up) = &swapped[0] else { panic!("{said:#?}") };
        assert_eq!(args(up)[0..5], [Arg::Str("xbox_wireless_controller"), Arg::Str("south"), Arg::Int(0), Arg::Float(0.0), Arg::Int(-1)]);
        let Packet::Devices(gone) = &swapped[1] else { panic!("{said:#?}") };
        assert_eq!(args(gone), [Arg::Int(0)]);
        let Packet::Devices(here) = &swapped[2] else { panic!("{said:#?}") };
        assert_eq!(args(here), [Arg::Int(1), Arg::Str("dualsense_wireless_controller"), Arg::Int(1)]);
        let Packet::Event(down) = &swapped[3] else { panic!("{said:#?}") };
        assert_eq!(args(down)[0..5], [Arg::Str("dualsense_wireless_controller"), Arg::Str("east"), Arg::Int(1), Arg::Float(1.0), Arg::Int(1)]);

        // a pad whose shape changes in its slot is another pad too
        second.pressed.push(0);
        second.values.push(0.0);
        let reshaped = look(&mut pads, &[(0, &second)], 4);
        assert_eq!(pushes(&reshaped).len(), 2, "it left and arrived");
    }

    #[test]
    fn a_verb_comes_to_what_it_does_natively_and_one_that_is_no_verb_is_refused_as_natively() {
        use clockwork_osc::Refusal;
        let verb = |address: &str, write: &dyn Fn(&mut clockwork_osc::wire::Writer<'_>) -> Result<(), clockwork_osc::wire::Unwritable>| {
            let mut buf = [0u8; 256];
            clockwork_osc::wire::message(&mut buf, address, |w| write(w)).unwrap().to_vec()
        };
        let bare = |address: &str| verb(address, &|_| Ok(()));
        let mut pads = BrowserPads::new();
        look(&mut pads, &[(0, &Pad::new("Xbox Wireless Controller"))], 1);
        let handle = pads.handle(0).unwrap().to_string();

        // what there is, for whoever asked: by asking, and by asking to be told
        let reply = devices_reply(&pads);
        assert_eq!(pads.verb(&bare(clockwork_sys!("gamepad/devices/list"))), Ok(Some(Packet::Reply(reply.clone()))));
        assert_eq!(pads.verb(&bare(clockwork_sys!("gamepad/notify/subscribe"))), Ok(Some(Packet::Reply(reply))));
        assert_eq!(pads.verb(&bare(clockwork_sys!("gamepad/notify/unsubscribe"))), Ok(None));

        // a mute that changes something tells the devices, and the pad is then not heard
        let mute = verb(clockwork_sys!("gamepad/enable"), &|w| w.str(&handle)?.int(0).map(drop));
        assert_eq!(pads.verb(&mute), Ok(Some(Packet::Devices(pads.devices()))));
        assert_eq!(pads.verb(&mute), Ok(None));
        assert_eq!(pads.rows(), vec![(handle.clone(), false)]);
        assert_eq!(pads.verb(&bare(clockwork_sys!("gamepad/refresh"))), Ok(Some(Packet::Devices(pads.devices()))));

        // a rumble is the page's to do: handed back as it came
        let rumble = verb(clockwork_sys!("gamepad/out/rumble"), &|w| w.str("*")?.float(1.0)?.float(0.5)?.int(100).map(drop));
        assert_eq!(pads.verb(&rumble), Ok(Some(Packet::ForPads(rumble.clone()))));

        // refused in the words every host uses: a mute that names no pad is malformed, here as natively
        assert_eq!(pads.verb(&bare(clockwork_sys!("gamepad/enable"))), Err(Refusal::Malformed));
        assert_eq!(pads.verb(&bare(clockwork_sys!("gamepad/bogus"))), Err(Refusal::Unknown));
        assert_eq!(pads.verb(&[]), Err(Refusal::Malformed));
    }

    #[test]
    fn the_packets_are_framed_for_the_page_one_after_another() {
        assert_eq!(framed(&[]), None, "nothing to send: nothing made");
        let bytes = framed(&[Packet::Event(vec![1, 2, 3]), Packet::Devices(vec![]), Packet::Devices(vec![9; 300])]).unwrap();
        assert_eq!(bytes[..8], [0, 3, 0, 0, 0, 1, 2, 3]);
        assert_eq!(bytes[8..13], [1, 0, 0, 0, 0]);
        assert_eq!(bytes[13..18], [1, 44, 1, 0, 0], "300 as four bytes, low first");
        assert_eq!(bytes.len(), 18 + 300);
        // an answer, a verb for the pads, and a refusal in the words every host uses
        assert_eq!(framed(&[Packet::Reply(vec![7]), Packet::ForPads(vec![8, 8])]).unwrap(), [2, 1, 0, 0, 0, 7, 3, 2, 0, 0, 0, 8, 8]);
        let refused = framed_refusal(Refusal::Malformed);
        assert_eq!(refused[..5], [4, 9, 0, 0, 0]);
        assert_eq!(&refused[5..], b"malformed");
        assert_eq!(&framed_refusal(Refusal::Unknown)[5..], b"unknown clockwork verb");
    }
}
