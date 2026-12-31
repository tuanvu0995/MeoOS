/* US keyboard layout (include/keymap.h). Key codes are Linux evdev codes, as virtio-input reports them. */
#include "keymap.h"
#include "win.h"

/* codes 0..57: Esc, the digit row, the three letter rows, space */
static const char plain[58] = {
    0, 0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0, 'q','w','e','r','t','y','u','i','o','p','[',']', 0, 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\', 'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' ' };
static const char shifted[58] = {
    0, 0, '!','@','#','$','%','^','&','*','(',')','_','+', 0, 0, 'Q','W','E','R','T','Y','U','I','O','P','{','}', 0, 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|', 'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' ' };

unsigned keymap_modifier(int code)
{
    switch (code) {
    case 42: case 54: return KM_SHIFT;
    case 29: case 97: return KM_CTRL;
    case 56: case 100: return KM_ALT;
    case 125: case 126: return KM_LEADER;
    default: return 0;
    }
}

int keymap_swap_leader(int code)
{
    switch (code) {
    case 56: return 125;
    case 100: return 126;
    case 125: return 56;
    case 126: return 100;
    default: return code;
    }
}

unsigned keymap_event_mods(unsigned mods, uint32_t key)
{
    return (mods & KM_LEADER) && key < 0x100 ? mods | KM_CTRL : mods;
}

bool keymap_translate(int code, unsigned state, uint32_t *key, uint32_t *ch)
{
    uint32_t k = 0, c = 0;
    switch (code) {
    case 1: k = WK_ESC; break;          case 14: k = WK_BACKSPACE; break;   case 15: k = WK_TAB; break;
    case 28: case 96: k = WK_ENTER; break;                                  case 111: k = WK_DELETE; break;
    case 110: k = WK_INSERT; break;     case 105: k = WK_LEFT; break;       case 106: k = WK_RIGHT; break;
    case 103: k = WK_UP; break;         case 108: k = WK_DOWN; break;       case 102: k = WK_HOME; break;
    case 107: k = WK_END; break;        case 104: k = WK_PGUP; break;       case 109: k = WK_PGDN; break;
    case 87: k = WK_F1 + 10; break;     case 88: k = WK_F1 + 11; break;
    case 86: k = '\\'; c = (state & KM_SHIFT) ? '|' : '\\'; break;         /* the extra key of ISO keyboards */
    case 98: k = c = '/'; break;        case 55: k = c = '*'; break;        /* numpad operators */
    case 74: k = c = '-'; break;        case 78: k = c = '+'; break;        case 117: k = c = '='; break;
    default:
        if (code >= 59 && code <= 68) k = (uint32_t)(WK_F1 + code - 59);
        else if (code >= 71 && code <= 83) {                                /* numpad 7 8 9 - 4 5 6 + 1 2 3 0 . */
            static const char num[13] = { '7','8','9', 0, '4','5','6', 0, '1','2','3','0','.' };
            static const uint16_t nav[13] = { WK_HOME, WK_UP, WK_PGUP, 0, WK_LEFT, 0, WK_RIGHT, 0, WK_END, WK_DOWN, WK_PGDN, WK_INSERT, WK_DELETE };
            if (state & KM_NUM) k = c = (uint8_t)num[code - 71];
            else k = nav[code - 71];
        } else if (code > 0 && code < 58 && plain[code]) {
            bool shift = (state & KM_SHIFT) != 0;
            k = (uint8_t)plain[code];
            if (k >= 'a' && k <= 'z' && (state & KM_CAPS)) shift = !shift;
            c = (uint8_t)(shift ? shifted[code] : plain[code]);
        }
        break;
    }
    if (!k) return false;
    if (state & (KM_CTRL | KM_ALT | KM_LEADER)) c = 0;                                  /* a shortcut, not text */
    *key = k;
    *ch = c;
    return true;
}
