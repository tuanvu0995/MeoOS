//! An administrator's approval of what a program asks the kernel to do (gui/admin.c): the one way all of this
//! crate asks. A program cannot read a password itself: the system shows its own dialog, and a grant is good for
//! this program, this action and this target only. The `pkg` and `update` commands of the terminal are kernel
//! commands, which ask for the password on the terminal instead (shell_ask_admin, shell/cmd_user.c).

use alloc::string::String;
use meokit::sys;

pub use meokit::sys::AdminAnswer as Answer;

/// What every refusal says.
pub const REFUSED: &str = "an administrator did not approve it";

/// Ask an administrator, in the system's dialog: Ok if approved, else what the dialog answered.
pub fn ask(action: &str, target: &str) -> Result<(), Answer> {
    match sys::admin_request(action, target) {
        Answer::Granted => Ok(()),
        other => Err(other),
    }
}

/// As `ask`, for one who only needs to know that it was not approved.
pub fn require(action: &str, target: &str) -> Result<(), String> {
    ask(action, target).map_err(|_| String::from(REFUSED))
}

/// As `require`, for what root may do without asking.
pub fn require_unless_root(action: &str, target: &str) -> Result<(), String> {
    if sys::uid() == 0 {
        return Ok(());
    }
    require(action, target)
}
