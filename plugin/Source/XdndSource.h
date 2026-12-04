#pragma once
#include <juce_core/juce_core.h>

// Linux only: drags files out of the plugin window with XDND from a thread of our own, on our own X
// connection. JUCE's external drag doesn't work inside native Ableton Live: the editor is embedded, so
// JUCE places it at the screen's top-left corner and misjudges when the pointer leaves it, and Live
// (Qt, in the same process and on the same thread as JUCE's message loop) asks for the dropped files
// and waits for them, so JUCE can never answer. This thread answers on its own.
namespace xdnd
{
    // Starts a drag of these files (absolute paths) while the left button is held. The drag follows the
    // pointer until the button is released and drops onto the XDND-aware window under it. False when a
    // drag is already running or X isn't there.
    bool startFileDrag (const juce::StringArray& paths);

    bool isDragging();
}
