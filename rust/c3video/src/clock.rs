//! The playback clock and the choice of the picture to show. Sound sets the pace, because the ear notices a gap and
//! the eye does not notice a picture that comes a few milliseconds early or late; without sound the system clock
//! does. All times are microseconds; `real` is a monotonic system time that the caller reads.

/// Differences between the sound position and the clock above this are followed at once: after a seek, or when the
/// sound stopped for lack of data. Smaller ones are evened out, so that pictures do not jitter with the readings.
const JUMP: i64 = 100_000;

/// The time in the film as a function of the system time.
#[derive(Clone, Copy, Debug, Default)]
pub struct Clock {
    film: i64,
    real: i64,
    running: bool,
}

impl Clock {
    /// Set the film time, for a start or a seek. A stopped clock stays stopped.
    pub fn set(&mut self, film: i64, real: i64) {
        (self.film, self.real) = (film, real);
    }

    pub fn start(&mut self, real: i64) {
        if !self.running {
            self.real = real;
            self.running = true;
        }
    }

    pub fn stop(&mut self, real: i64) {
        self.set(self.now(real), real);
        self.running = false;
    }

    pub fn is_running(&self) -> bool {
        self.running
    }

    /// The film time at `real`.
    pub fn now(&self, real: i64) -> i64 {
        if self.running {
            self.film.saturating_add(real.saturating_sub(self.real).max(0))
        } else {
            self.film
        }
    }

    /// Follow the sound: at the system time `real`, the sound of film time `heard` was leaving the speaker.
    pub fn follow(&mut self, heard: i64, real: i64) {
        if !self.running {
            return;
        }
        let now = self.now(real);
        let off = heard.saturating_sub(now);
        let step = if off.abs() > JUMP { off } else { off / 8 };
        self.set(now.saturating_add(step), real);
    }
}

/// What to do with the decoded pictures that are waiting.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Choice {
    /// How many pictures at the front of the queue are too old: throw them away.
    pub late: usize,
    /// Show the picture that is then at the front.
    pub show: bool,
    /// Film time at which to look again; `None` when no later picture is waiting.
    pub next: Option<i64>,
}

/// Choose among waiting pictures with the given presentation times, in rising order, at film time `now`. A picture
/// is shown from its time until the time of the next one, however long that is. `early` is how much before its time
/// a picture may be shown: half the time between two screen updates is right.
pub fn choose(times: impl IntoIterator<Item = i64>, now: i64, early: i64) -> Choice {
    let until = now.saturating_add(early);
    let (mut due, mut next) = (0usize, None);
    for time in times {
        if time > until {
            next = Some(time);
            break;
        }
        due += 1;
    }
    Choice { late: due.saturating_sub(1), show: due != 0, next }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn runs_stops_and_jumps() {
        let mut c = Clock::default();
        c.set(5_000, 100);
        assert_eq!(c.now(900), 5_000);
        c.start(1_000);
        c.start(1_200);
        assert_eq!(c.now(1_500), 5_500);
        assert_eq!(c.now(900), 5_000, "never before its start");
        c.stop(2_000);
        assert_eq!((c.now(9_000), c.is_running()), (6_000, false));
        c.follow(1, 9_000);
        assert_eq!(c.now(9_000), 6_000, "a stopped clock follows nothing");
        c.start(10_000);
        c.set(70, 10_500);
        assert_eq!(c.now(10_510), 80);
    }

    #[test]
    fn follows_sound_that_runs_slower() {
        // sound hardware 0.1 % slow, read every 20 ms with up to 3 ms of noise
        let (mut c, mut last) = (Clock::default(), 0);
        c.start(0);
        for i in 1..5_000i64 {
            let real = i * 20_000;
            let heard = real * 999 / 1000;
            c.follow(heard + (i * 7919 % 6_000) - 3_000, real);
            let now = c.now(real);
            assert!(now > last, "time goes forward");
            last = now;
            assert!((now - heard).abs() < 3_500, "{}", now - heard);
        }
        // the sound was held up for half a second
        c.follow(last - 500_000, 100_000_000);
        assert_eq!(c.now(100_000_000), last - 500_000);
    }

    #[test]
    fn picks_the_newest_picture_that_is_due() {
        let times = [0, 40, 80, 120];
        let pick = |now| choose(times, now, 8);
        assert_eq!(pick(-20), Choice { late: 0, show: false, next: Some(0) });
        assert_eq!(pick(-8), Choice { late: 0, show: true, next: Some(40) });
        assert_eq!(pick(31), Choice { late: 0, show: true, next: Some(40) });
        assert_eq!(pick(75), Choice { late: 2, show: true, next: Some(120) });
        assert_eq!(pick(9_999), Choice { late: 3, show: true, next: None });
        assert_eq!(choose([], 5, 8), Choice { late: 0, show: false, next: None });
    }
}
