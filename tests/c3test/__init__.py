"""c3test: drive MeoOS in QEMU for automated tests (serial console + QMP). Python standard library only."""
from .vm import Vm, TestFailure, Skip, check, check_eq, check_in, cores, load_arch, wait_for    # noqa: F401
from .vm import POPUP_NONE, POPUP_START, POPUP_APPS, POPUP_QUICK, POPUP_POWER, POPUP_WINDOW_MENU, POPUP_WINDOW_LIST, POPUP_PRIVACY    # noqa: F401
