#pragma once

#include <cstdint>
#include <expected>
#include <string>

// Turning towards a face, and the small body movements while Jarvis talks. All of it drives the wheels only (no neck).
//
// A look is one picture sent to the own server (POST /mcp/vision/face on the OTA address' host), which answers where the biggest face is.
// The turn is worked out by the robot: its duration follows from how far off-centre the face is and from the turning speed the robot has learned from its own
// earlier turns; the power is face_power (80% for small corrections, never lower); the margin before it turns at all is face_deadzone.
//   FaceMe()   one-shot "look at me": at most four pictures. Each one is inspected first, then the robot decides where and how far to turn (towards the face), and takes the next picture,
//              until the face is in the middle. No face in the first picture: a small pan (a quarter of the picture to one side, look, as far to the other side,
//              look, back to the start), never a long turn one way.
//   follow     the follow_mode setting: a background task repeats a look every follow_ms while Jarvis is idle.
//   eyes       the eyes_follow setting: the same looks, but Jarvis stays where it is and only the eyes on the screen slide towards the face (eyes_range pixels at most,
//              eyes_invert swaps left and right). Follow mode and Face me use the eyes too, whatever eyes_follow says: the eyes look at the face, then the wheels turn to it.
//   TalkTick() every 100 ms (own timer): while Jarvis speaks and sound is really coming out of the speaker, now and then a quick left-right sway, matched to the current emotion.
namespace walle_track {

struct Face {
    bool found = false;
    float x = 0;      // centre of the biggest face: -1 = left edge of the picture, +1 = right edge
    float y = 0;      // and from the top (-1) to the bottom (+1) of the picture
    float width = 0;  // its width as a part of the picture width
    int count = 0;    // faces seen
};

// Creates the worker task and switches follow mode off (it is never on after a restart).
void Start();
// Tells the worker that a setting (follow_mode) changed or a one-shot was asked for.
void Wake();

// One picture and one server round trip. Blocks for a second or two.
std::expected<Face, std::string> Look();
// One-shot, blocking (about 3 to 8 s): returns what to tell the user.
std::expected<std::string, std::string> FaceMe();
// Same, but on the worker task (for the settings page and the app): returns at once.
void FaceMeLater();
// The greeter: FaceMe on the worker task, then Application::DeviceCall(text) - but only when it ended facing a face (nobody there any more: nothing is said).
void FaceMeThenCall(const std::string& text);

// True while a look or a correction is under way; the talking movements wait for it.
bool Busy();

// Cumulative since boot, for /api/status and the live stats window: looks that got an answer from the server, and how many of those had a face in them.
uint32_t Looks();
uint32_t LooksFound();

// Called every 100 ms by its own timer. Does a talking movement now and then while sound is coming out of the speaker.
void TalkTick();

}  // namespace walle_track
