#pragma once

namespace babble::crash {

// Call this one time early in main to write a backtrace to the log on a fatal signal.
void install();

// Gives the calling thread a separate signal stack, so that the handler can report a stack overflow in this thread.
void use_alt_stack();

}
