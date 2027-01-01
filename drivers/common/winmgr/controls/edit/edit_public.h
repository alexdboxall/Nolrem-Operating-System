#pragma once

#define EDIT_WRAP_NONE      0       /* never: one line, however wide it is */
#define EDIT_WRAP_WORD      1       /* at the last space that fits (or in the middle of a word that is too wide for a line) */
#define EDIT_WRAP_CHAR      2       /* after the last character that fits */

#define EDIT_CLASS_NAME     ".edit"

/* Makes the window class. */
void WmInitEditControl(void);
