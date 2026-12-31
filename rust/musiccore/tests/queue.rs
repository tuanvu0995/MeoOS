//! The queue, and saving it.
use musiccore::library::{Details, Library, Stamp};
use musiccore::queue::{Queue, Repeat};
use musiccore::session::Session;
use musiccore::SongId;

fn ids(n: std::ops::Range<u32>) -> Vec<SongId> {
    n.map(SongId).collect()
}

fn next(q: &Queue) -> Vec<u32> {
    q.upcoming().map(|s| s.0).collect()
}

#[test]
fn plays_a_list_to_its_end() {
    let mut q = Queue::new(1);
    assert_eq!(q.play(&ids(0..3), Some(1)), Some(SongId(1)));
    assert_eq!((q.following(), next(&q)), (Some(SongId(2)), vec![2]));
    assert_eq!(q.back(), Some(SongId(0)));
    assert_eq!(q.back(), Some(SongId(0)));
    assert_eq!(q.skip_to(1), Some(SongId(2)));
    assert_eq!((q.following(), q.advance(true), q.current()), (None, None, None));
    assert!(next(&q).is_empty());
    assert_eq!((q.back(), q.advance(false), q.skip_to(4)), (None, None, None));
    assert_eq!(q.play(&[], None), None);
}

#[test]
fn repeat() {
    let mut q = Queue::new(1);
    q.play(&ids(0..2), Some(1));
    q.set_repeat(Repeat::One);
    assert_eq!((q.following(), q.advance(true)), (Some(SongId(1)), Some(SongId(1))));
    // "Next" leaves the song although it repeats
    assert_eq!(q.advance(false), Some(SongId(0)));
    q.set_repeat(Repeat::All);
    assert_eq!(q.back(), Some(SongId(1)));
    assert_eq!((q.following(), q.advance(true)), (Some(SongId(0)), Some(SongId(0))));
}

#[test]
fn play_next_keeps_the_order_of_choosing() {
    let mut q = Queue::new(1);
    assert!(q.play_next(&ids(0..2)));
    assert!(!q.play_next(&ids(10..12)));
    assert!(!q.play_next(&ids(20..21)));
    q.add(&ids(30..31));
    assert_eq!(next(&q), [10, 11, 20, 1, 30]);
    q.advance(true);
    q.play_next(&ids(40..41));
    assert_eq!(next(&q), [11, 20, 40, 1, 30]);
    q.remove(&[0, 3]);
    assert_eq!(next(&q), [20, 40, 30]);
    q.play_next(&ids(50..51));
    assert_eq!(next(&q), [20, 40, 50, 30]);
    q.reorder(&[2, 3], 0);
    assert_eq!(next(&q), [50, 30, 20, 40]);
    q.clear();
    assert_eq!((q.current(), next(&q).len()), (Some(SongId(10)), 0));
}

#[test]
fn shuffle_keeps_every_song_and_comes_back() {
    let mut q = Queue::new(99);
    q.play(&ids(0..100), Some(5));
    q.play_next(&ids(500..502));
    q.set_shuffle(true);
    let mixed = next(&q);
    assert_eq!(mixed[..2], [500, 501]);
    let mut sorted = mixed.clone();
    sorted.sort();
    assert_ne!(mixed, sorted);
    assert_eq!(sorted, (6..100).chain(500..502).collect::<Vec<_>>());
    q.skip_to(1);
    q.set_shuffle(false);
    assert_eq!((q.current(), next(&q)), (Some(SongId(501)), (6..100).collect()));
    // a list that starts shuffled has the songs before the chosen one as well
    q.set_shuffle(true);
    assert_eq!(q.play(&ids(0..100), Some(50)), Some(SongId(50)));
    assert_eq!(next(&q).len(), 99);
    q.set_shuffle(false);
    assert_eq!(next(&q), (51..100).collect::<Vec<_>>());
}

#[test]
fn shuffle_starts_anywhere_and_is_even() {
    let mut first = [0; 10];
    let mut q = Queue::new(7);
    q.set_shuffle(true);
    for _ in 0..10_000 {
        first[q.play(&ids(0..10), None).unwrap().0 as usize] += 1;
    }
    assert!(first.iter().all(|n| (850..1150).contains(n)), "{first:?}");
}

/// Random use against the rules that must always hold.
#[test]
fn no_sequence_of_calls_breaks_it() {
    let mut r = 0x1234_5678_9abc_def1u64;
    let mut rnd = |n: u64| {
        r ^= r << 13;
        r ^= r >> 7;
        r ^= r << 17;
        (r >> 9) % n
    };
    let mut q = Queue::new(3);
    for _ in 0..200_000 {
        let len = q.upcoming().len() as u64;
        let picked: Vec<usize> = (0..len as usize).filter(|_| rnd(4) == 0).collect();
        match rnd(13) {
            0 if rnd(6) == 0 => drop(q.play(&ids(0..rnd(20) as u32), Some(rnd(25) as usize))),
            1 => drop(q.play_next(&ids(0..rnd(4) as u32))),
            2 => drop(q.add(&ids(0..rnd(4) as u32))),
            3 => q.remove(&picked),
            4 => q.reorder(&picked, rnd(len + 1) as usize),
            5 => q.set_shuffle(rnd(2) == 0),
            6 => q.set_repeat([Repeat::Off, Repeat::All, Repeat::One][rnd(3) as usize]),
            7 => drop(q.back()),
            8 => drop(q.skip_to(rnd(len + 2) as usize)),
            9 if rnd(8) == 0 => q.clear(),
            10 if rnd(4) == 0 => q.renew(|s| (s.0 != 3).then_some(s)),
            _ => {
                let expected = q.following();
                assert_eq!(q.advance(true), expected);
            }
        }
        assert!(q.current().is_some() || q.upcoming().len() == 0);
        assert!(q.upcoming().len() < 100_000);
    }
}

#[test]
fn the_session_goes_on() {
    let mut lib = Library::new();
    for i in 0..5 {
        lib.add(&format!("/m/{i}.mp3"), Stamp::default(), &Details::default());
    }
    let mut s = Session::new(1);
    s.queue.play(&ids(0..5), Some(1));
    s.queue.set_shuffle(true);
    s.queue.set_repeat(Repeat::All);
    (s.position_ms, s.volume) = (1234, 40);
    let file = s.save(&lib);
    let mut again = Session::load(file.as_bytes(), &lib, 2);
    assert_eq!(
        (
            again.position_ms,
            again.volume,
            again.queue.repeat(),
            again.queue.shuffle()
        ),
        (1234, 40, Repeat::All, true)
    );
    assert_eq!(
        (again.queue.current(), next(&again.queue)),
        (s.queue.current(), next(&s.queue))
    );
    again.queue.set_shuffle(false);
    assert_eq!(next(&again.queue), [2, 3, 4]);

    // without the song that was playing there is nothing to go on with
    let mut less = Library::new();
    less.add("/m/3.mp3", Stamp::default(), &Details::default());
    let gone = Session::load(file.as_bytes(), &less, 2);
    assert_eq!((gone.queue.current(), gone.position_ms, gone.volume), (None, 0, 40));
}
