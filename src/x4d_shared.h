// What the plug-in, the MIDI agent and the test harness agree on.
#ifndef X4D_SHARED_H
#define X4D_SHARED_H
#include <stdint.h>

#define X4D_VERSION "0.1.0"
#define X4D_BUNDLE_ID "org.xone4d.driver"
#define X4D_DEVICE_UID "Xone4D:0A4A:FF4D"
#define X4D_MODEL_UID "Xone4D"
#define X4D_DEVICE_NAME "Xone:4D"
#define X4D_MANUFACTURER "Allen & Heath (open driver)"

// Custom properties of the audio device (global scope, main element):
//   kX4dPropertyMidiIn   read:  CFData with X4dMidiWire records, oldest first. Reading takes them out of the queue.
//                               A change notification is sent when messages have arrived.
//   kX4dPropertyMidiOut  write: CFData with raw MIDI bytes for the mixer (LEDs). Error if the queue is full.
//   kX4dPropertyStatus   read:  CFString, one line of counters for humans.
enum { kX4dPropertyMidiIn = 'x4mi', kX4dPropertyMidiOut = 'x4mo', kX4dPropertyStatus = 'x4st' };

typedef struct {
    uint64_t host_time;          // mach_absolute_time() of the arrival
    uint8_t len, b[3];           // one complete message, 1..3 bytes (the 4D sends no system exclusive)
    uint32_t pad;
} X4dMidiWire;                   // 16 bytes
#endif
