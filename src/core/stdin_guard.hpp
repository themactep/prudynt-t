#pragma once

// Call first in main(), before any thread exists. Returns false if descriptor
// 0 could not be held on /dev/null; close() then behaves as usual.
bool reserve_stdin();

// close(0) calls ignored since reserve_stdin().
unsigned ignored_stdin_closes();
