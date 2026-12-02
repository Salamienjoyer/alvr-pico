//! alvr-pico: desktop ("PC") mode, Virtual Desktop style.
//!
//! Double-press (or hold) ☰ on the left controller in a game → the Windows desktop appears on
//! a virtual screen in front of you, the game keeps running behind it with its input paused.
//! Same gesture again → back into the game. A single press still opens the game's own menu.
//!
//! This module owns the logic (gestures, screen placement, laser pointer, mouse mapping);
//! capture, rendering and mouse injection are in C++ (cpp/platform/win32/DesktopView.cpp).

use crate::bindings::{
    DesktopMouseButton, DesktopMouseMove, DesktopMouseScroll, FfiDesktopView, GetDesktopAspect,
    GetDesktopStatus, SetDesktopView,
};
use alvr_common::{
    LEFT_MENU_CLICK_ID, LEFT_THUMBSTICK_CLICK_ID, LEFT_THUMBSTICK_Y_ID, LEFT_TRIGGER_CLICK_ID,
    LEFT_TRIGGER_VALUE_ID, LEFT_Y_CLICK_ID, Pose, RIGHT_B_CLICK_ID, RIGHT_THUMBSTICK_CLICK_ID,
    RIGHT_THUMBSTICK_Y_ID, RIGHT_TRIGGER_CLICK_ID, RIGHT_TRIGGER_VALUE_ID,
    glam::Vec3,
};
use alvr_packets::{ButtonEntry, ButtonValue};
use std::{
    collections::HashMap,
    time::{Duration, Instant},
};

const DOUBLE_WINDOW: Duration = Duration::from_millis(300);
const LONG_PRESS: Duration = Duration::from_millis(500);
const GAME_MENU_PULSE: Duration = Duration::from_millis(80);
const SCREEN_DISTANCE: f32 = 1.6;
const SCREEN_WIDTH: f32 = 2.2;

// ---------------- ☰ gestures ----------------

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum MenuEvent {
    Short,
    Double,
    Long,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum GestureState {
    Idle,
    Down1(Instant),
    Up1(Instant),
    WaitRelease,
}

/// Single press = game menu (sent after the double-press window), double/long = desktop toggle.
pub struct MenuGesture {
    state: GestureState,
}

impl Default for MenuGesture {
    fn default() -> Self {
        Self {
            state: GestureState::Idle,
        }
    }
}

impl MenuGesture {
    /// Feed the button state (or just time passing with the last state).
    pub fn update(&mut self, down: bool, now: Instant) -> Option<MenuEvent> {
        match self.state {
            GestureState::Idle => {
                if down {
                    self.state = GestureState::Down1(now);
                }
                None
            }
            GestureState::Down1(t) => {
                if !down {
                    self.state = GestureState::Up1(now);
                    None
                } else if now.saturating_duration_since(t) >= LONG_PRESS {
                    self.state = GestureState::WaitRelease;
                    Some(MenuEvent::Long)
                } else {
                    None
                }
            }
            GestureState::Up1(t) => {
                if down {
                    self.state = GestureState::WaitRelease;
                    Some(MenuEvent::Double)
                } else if now.saturating_duration_since(t) >= DOUBLE_WINDOW {
                    self.state = GestureState::Idle;
                    Some(MenuEvent::Short)
                } else {
                    None
                }
            }
            GestureState::WaitRelease => {
                if !down {
                    self.state = GestureState::Idle;
                }
                None
            }
        }
    }
}

// ---------------- screen geometry ----------------

/// Flat screen: centre, yaw (facing +Z rotated by yaw), width, height.
#[derive(Clone, Copy, Debug)]
pub struct Screen {
    pub center: Vec3,
    pub yaw: f32,
    pub width: f32,
    pub height: f32,
}

impl Screen {
    /// In front of the head (yaw only, so the screen stays upright).
    pub fn in_front_of(head: Pose, distance: f32, width: f32, aspect: f32) -> Self {
        let f = head.orientation * Vec3::NEG_Z;
        let yaw = (-f.x).atan2(-f.z);
        let forward = Vec3::new(-yaw.sin(), 0.0, -yaw.cos());
        Self {
            center: head.position + forward * distance,
            yaw,
            width,
            height: width / aspect.max(0.3),
        }
    }

    /// Ray hit → (u, v) from the top-left, if it lands on the screen (with a small margin).
    pub fn hit(&self, origin: Vec3, dir: Vec3) -> Option<(f32, f32)> {
        let normal = Vec3::new(self.yaw.sin(), 0.0, self.yaw.cos());
        let right = Vec3::new(self.yaw.cos(), 0.0, -self.yaw.sin());
        let denom = dir.dot(normal);
        if denom > -1e-4 {
            return None; // parallel or pointing away from the screen
        }
        let t = (self.center - origin).dot(normal) / denom;
        if t <= 0.0 {
            return None;
        }
        let local = origin + dir * t - self.center;
        let u = local.dot(right) / self.width + 0.5;
        let v = 0.5 - local.y / self.height;
        let margin = 0.02;
        ((-margin..=1.0 + margin).contains(&u) && (-margin..=1.0 + margin).contains(&v))
            .then(|| (u.clamp(0.0, 1.0), v.clamp(0.0, 1.0)))
    }
}

// ---------------- mode ----------------

pub struct DesktopMode {
    pub active: bool,
    gesture: MenuGesture,
    menu_down: bool,
    game_menu_release_at: Option<Instant>,
    screen: Option<Screen>,
    head: Option<Pose>,
    aims: [Option<Pose>; 2],
    active_hand: usize,
    pointer: Option<(f32, f32)>,
    last_sent: Option<(f32, f32)>,
    // What SteamVR currently believes about each button, so entering desktop mode can let go
    // of everything the game sees as held.
    forwarded: HashMap<u64, ButtonValue>,
    trigger: [f32; 2],
    trigger_down: [bool; 2],
    right_click_down: bool,
    stick_y: [f32; 2],
    stick_click: [bool; 2],
    last_scroll: Instant,
    capture_status: i32,
    last_status_check: Instant,
}

impl Default for DesktopMode {
    fn default() -> Self {
        Self {
            active: false,
            gesture: MenuGesture::default(),
            menu_down: false,
            game_menu_release_at: None,
            screen: None,
            head: None,
            aims: [None; 2],
            active_hand: 1,
            pointer: None,
            last_sent: None,
            forwarded: HashMap::new(),
            trigger: [0.0; 2],
            trigger_down: [false; 2],
            right_click_down: false,
            stick_y: [0.0; 2],
            stick_click: [false; 2],
            last_scroll: Instant::now(),
            capture_status: 0,
            last_status_check: Instant::now(),
        }
    }
}

fn hand_of(id: u64) -> Option<usize> {
    if id == *LEFT_TRIGGER_VALUE_ID
        || id == *LEFT_TRIGGER_CLICK_ID
        || id == *LEFT_THUMBSTICK_Y_ID
        || id == *LEFT_THUMBSTICK_CLICK_ID
    {
        Some(0)
    } else if id == *RIGHT_TRIGGER_VALUE_ID
        || id == *RIGHT_TRIGGER_CLICK_ID
        || id == *RIGHT_THUMBSTICK_Y_ID
        || id == *RIGHT_THUMBSTICK_CLICK_ID
    {
        Some(1)
    } else {
        None
    }
}

fn value_f32(v: ButtonValue) -> f32 {
    match v {
        ButtonValue::Binary(b) => {
            if b {
                1.0
            } else {
                0.0
            }
        }
        ButtonValue::Scalar(s) => s,
    }
}

impl DesktopMode {
    /// Button changes from the headset. Returns what should still reach SteamVR.
    pub fn on_buttons(&mut self, entries: Vec<ButtonEntry>, now: Instant) -> Vec<ButtonEntry> {
        let mut out = Vec::new();
        for entry in entries {
            if entry.path_id == *LEFT_MENU_CLICK_ID {
                self.menu_down = value_f32(entry.value) > 0.5;
                if let Some(ev) = self.gesture.update(self.menu_down, now) {
                    out.extend(self.on_gesture(ev, now));
                }
                continue; // the game gets ☰ only as a pulse after a single press
            }
            if self.active {
                self.desktop_input(entry.path_id, entry.value);
            } else {
                self.forwarded.insert(entry.path_id, entry.value);
                out.push(entry);
            }
        }
        out
    }

    /// Called often (every few ms): gesture timeouts, game-menu pulse end, scrolling.
    pub fn tick(&mut self, now: Instant) -> Vec<ButtonEntry> {
        let mut out = Vec::new();
        if let Some(ev) = self.gesture.update(self.menu_down, now) {
            out.extend(self.on_gesture(ev, now));
        }
        if let Some(t) = self.game_menu_release_at
            && now >= t
        {
            self.game_menu_release_at = None;
            out.push(ButtonEntry {
                path_id: *LEFT_MENU_CLICK_ID,
                value: ButtonValue::Binary(false),
            });
        }
        // Report how the desktop is being captured (shows up in the ALVR dashboard log).
        if self.active && now.saturating_duration_since(self.last_status_check) > Duration::from_millis(500) {
            self.last_status_check = now;
            let status = unsafe { GetDesktopStatus() };
            if status != self.capture_status {
                self.capture_status = status;
                match status {
                    2 => alvr_common::info!("Desktop mode: capturing with DXGI Desktop Duplication"),
                    3 => alvr_common::warn!(
                        "Desktop mode: DXGI Desktop Duplication unavailable, using slower GDI capture"
                    ),
                    -1 => alvr_common::warn!(
                        "Desktop mode: the desktop can't be captured (see DesktopView errors above)"
                    ),
                    _ => (),
                }
            }
        }
        if self.active {
            let y = if self.stick_y[0].abs() > self.stick_y[1].abs() {
                self.stick_y[0]
            } else {
                self.stick_y[1]
            };
            if y.abs() > 0.3 && now.saturating_duration_since(self.last_scroll) > Duration::from_millis(60)
            {
                self.last_scroll = now;
                unsafe { DesktopMouseScroll(y * 0.5) };
            }
        }
        out
    }

    fn on_gesture(&mut self, ev: MenuEvent, now: Instant) -> Vec<ButtonEntry> {
        match (self.active, ev) {
            // Game: a plain press is the game's menu button.
            (false, MenuEvent::Short) => {
                self.game_menu_release_at = Some(now + GAME_MENU_PULSE);
                vec![ButtonEntry {
                    path_id: *LEFT_MENU_CLICK_ID,
                    value: ButtonValue::Binary(true),
                }]
            }
            (false, MenuEvent::Double | MenuEvent::Long) => self.enter(),
            // Desktop: a plain press puts the screen back in front of you.
            (true, MenuEvent::Short) => {
                self.recenter();
                vec![]
            }
            (true, MenuEvent::Double | MenuEvent::Long) => {
                self.leave();
                vec![]
            }
        }
    }

    /// Into desktop mode: the screen appears in front of you; the game loses every held input.
    fn enter(&mut self) -> Vec<ButtonEntry> {
        self.active = true;
        self.recenter();
        self.trigger_down = [false; 2];
        self.right_click_down = false;
        alvr_common::info!("Desktop mode on");
        let mut release = Vec::new();
        for (&path_id, value) in self.forwarded.iter_mut() {
            let neutral = match *value {
                ButtonValue::Binary(true) => Some(ButtonValue::Binary(false)),
                ButtonValue::Scalar(s) if s != 0.0 => Some(ButtonValue::Scalar(0.0)),
                _ => None,
            };
            if let Some(n) = neutral {
                *value = n;
                release.push(ButtonEntry { path_id, value: n });
            }
        }
        self.push_view();
        release
    }

    fn leave(&mut self) {
        if self.trigger_down.iter().any(|d| *d) {
            unsafe { DesktopMouseButton(0, false) };
        }
        if self.right_click_down {
            unsafe { DesktopMouseButton(1, false) };
        }
        self.trigger_down = [false; 2];
        self.right_click_down = false;
        self.active = false;
        self.pointer = None;
        alvr_common::info!("Desktop mode off");
        self.push_view();
    }

    pub fn recenter(&mut self) {
        if let Some(head) = self.head {
            let aspect = unsafe { GetDesktopAspect() };
            self.screen = Some(Screen::in_front_of(head, SCREEN_DISTANCE, SCREEN_WIDTH, aspect));
        }
        self.push_view();
    }

    fn desktop_input(&mut self, id: u64, value: ButtonValue) {
        let v = value_f32(value);
        if id == *LEFT_TRIGGER_VALUE_ID || id == *RIGHT_TRIGGER_VALUE_ID || id == *LEFT_TRIGGER_CLICK_ID
            || id == *RIGHT_TRIGGER_CLICK_ID
        {
            let h = hand_of(id).unwrap_or(1);
            self.trigger[h] = v;
            // Hysteresis so a half-pulled trigger doesn't flicker clicks.
            let down = if self.trigger_down[h] { v > 0.4 } else { v > 0.6 };
            if down && !self.trigger_down[h] {
                self.active_hand = h; // whoever clicks owns the pointer
                if let Some((u, vv)) = self.pointer {
                    unsafe {
                        DesktopMouseMove(u, vv);
                        DesktopMouseButton(0, true);
                    }
                    self.trigger_down[h] = true;
                }
            } else if !down && self.trigger_down[h] {
                unsafe { DesktopMouseButton(0, false) };
                self.trigger_down[h] = false;
            }
            self.push_view();
        } else if id == *RIGHT_B_CLICK_ID || id == *LEFT_Y_CLICK_ID {
            let down = v > 0.5;
            if down != self.right_click_down && (self.pointer.is_some() || !down) {
                unsafe { DesktopMouseButton(1, down) };
                self.right_click_down = down;
            }
        } else if id == *LEFT_THUMBSTICK_Y_ID || id == *RIGHT_THUMBSTICK_Y_ID {
            self.stick_y[hand_of(id).unwrap_or(1)] = v;
        } else if id == *LEFT_THUMBSTICK_CLICK_ID || id == *RIGHT_THUMBSTICK_CLICK_ID {
            let h = hand_of(id).unwrap_or(1);
            let down = v > 0.5;
            if down && !self.stick_click[h] {
                self.recenter();
            }
            self.stick_click[h] = down;
        }
    }

    /// Latest head and controller aim poses (tracking space, same as SteamVR's).
    pub fn on_tracking(&mut self, head: Option<Pose>, aims: [Option<Pose>; 2]) {
        if head.is_some() {
            self.head = head;
        }
        self.aims = aims;
        if !self.active {
            return;
        }
        if self.screen.is_none() {
            self.recenter();
        }
        let Some(screen) = self.screen else { return };
        // The active hand points; fall back to the other one if it isn't tracked.
        let hand = if self.aims[self.active_hand].is_some() {
            self.active_hand
        } else {
            1 - self.active_hand
        };
        self.pointer = self.aims[hand].and_then(|aim| {
            let dir = aim.orientation * Vec3::NEG_Z;
            screen.hit(aim.position, dir)
        });
        if let Some((u, v)) = self.pointer
            && self
                .last_sent
                .is_none_or(|(lu, lv)| (lu - u).abs() > 0.0002 || (lv - v).abs() > 0.0002)
        {
            unsafe { DesktopMouseMove(u, v) };
            self.last_sent = Some((u, v));
        }
        self.push_view();
    }

    pub fn push_view(&self) {
        let screen = self.screen.unwrap_or(Screen {
            center: Vec3::new(0.0, 1.5, -SCREEN_DISTANCE),
            yaw: 0.0,
            width: SCREEN_WIDTH,
            height: SCREEN_WIDTH * 9.0 / 16.0,
        });
        let (pu, pv) = self.pointer.unwrap_or((0.5, 0.5));
        let view = FfiDesktopView {
            active: self.active,
            center: screen.center.to_array(),
            yaw: screen.yaw,
            width: screen.width,
            pointerU: pu,
            pointerV: pv,
            pointerVisible: self.active && self.pointer.is_some(),
            pointerPressed: self.trigger_down.iter().any(|d| *d),
        };
        unsafe { SetDesktopView(view) };
    }

    /// Headset gone: back to normal so the next session starts in the game.
    pub fn reset(&mut self) {
        if self.active {
            self.leave();
        }
        self.gesture = MenuGesture::default();
        self.menu_down = false;
        self.game_menu_release_at = None;
        self.forwarded.clear();
        self.screen = None;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alvr_common::glam::Quat;

    fn run(g: &mut MenuGesture, script: &[(bool, u64)], t: &mut Instant) -> Vec<MenuEvent> {
        let mut ev = Vec::new();
        for &(down, ms) in script {
            for _ in 0..ms / 5 {
                *t += Duration::from_millis(5);
                if let Some(e) = g.update(down, *t) {
                    ev.push(e);
                }
            }
        }
        ev
    }

    #[test]
    fn menu_gestures() {
        let mut t = Instant::now();
        let mut g = MenuGesture::default();
        assert_eq!(run(&mut g, &[(true, 100), (false, 400)], &mut t), [MenuEvent::Short]);
        let mut g = MenuGesture::default();
        assert_eq!(
            run(&mut g, &[(true, 80), (false, 120), (true, 80), (false, 400)], &mut t),
            [MenuEvent::Double]
        );
        let mut g = MenuGesture::default();
        assert_eq!(run(&mut g, &[(true, 1200), (false, 400)], &mut t), [MenuEvent::Long]);
        let mut g = MenuGesture::default();
        assert_eq!(
            run(&mut g, &[(true, 80), (false, 500), (true, 80), (false, 500)], &mut t),
            [MenuEvent::Short, MenuEvent::Short]
        );
    }

    #[test]
    fn screen_placement_and_hit() {
        // Looking down -Z from 1.6 m height: screen 1.6 m ahead, pointer straight at its centre.
        let head = Pose {
            orientation: Quat::IDENTITY,
            position: Vec3::new(0.0, 1.6, 0.0),
        };
        let s = Screen::in_front_of(head, 1.6, 2.0, 16.0 / 9.0);
        assert!((s.center - Vec3::new(0.0, 1.6, -1.6)).length() < 1e-5);
        let (u, v) = s.hit(Vec3::new(0.0, 1.6, 0.0), Vec3::NEG_Z).unwrap();
        assert!((u - 0.5).abs() < 1e-5 && (v - 0.5).abs() < 1e-5);
        // Up-left corner direction hits near (0, 0).
        let target = s.center + Vec3::new(-0.99, 0.56 - 0.001, 0.0);
        let (u, v) = s.hit(head.position, (target - head.position).normalize()).unwrap();
        assert!(u < 0.01 && v < 0.01, "{u} {v}");
        // Pointing away: no hit.
        assert!(s.hit(head.position, Vec3::Z).is_none());
        // Turned 90° left (yaw +90°): screen to the left (-X), still facing the user.
        let left = Pose {
            orientation: Quat::from_rotation_y(std::f32::consts::FRAC_PI_2),
            position: Vec3::new(0.0, 1.6, 0.0),
        };
        let s = Screen::in_front_of(left, 1.0, 2.0, 16.0 / 9.0);
        assert!((s.center - Vec3::new(-1.0, 1.6, 0.0)).length() < 1e-4, "{:?}", s.center);
        let (u, _) = s.hit(left.position, Vec3::NEG_X).unwrap();
        assert!((u - 0.5).abs() < 1e-4);
        // Right edge of that screen is towards -Z... (screen's right = user's right).
        let (u, _) = s
            .hit(left.position, (Vec3::new(-1.0, 1.6, -0.9) - left.position).normalize())
            .unwrap();
        assert!(u > 0.9, "{u}");
    }
}
