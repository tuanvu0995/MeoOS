//! The order of the cities "Add city" shows.

/// Does `name` begin with what was typed, ASCII case ignored?
pub fn starts_with(name: &str, query: &str) -> bool {
    let (name, query) = (name.as_bytes(), query.trim().as_bytes());
    name.len() >= query.len() && name[..query.len()].eq_ignore_ascii_case(query)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_that_start_with_the_query_come_first() {
        let mut names = ["Boston", "Edinburgh", "Tokyo", "Toronto"];
        names.sort_by_key(|n| !starts_with(n, " to"));
        assert_eq!(names, ["Tokyo", "Toronto", "Boston", "Edinburgh"]);
        assert!(starts_with("London", "") && !starts_with("Lon", "london"));
    }
}
