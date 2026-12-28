#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace CardenzaSim::Input {

void SetMatrixKey(std::size_t row, std::size_t column, bool pressed);
void SetHomeButton(bool pressed);
void ClearMatrixKeys();
// Simulates taking the SD card out (false) and putting it back (true, the default). Out when the system
// starts (os::system::Begin), the whole run is one without a card, as on the device.
void SetCardInserted(bool inserted);
// A microphone for hosts without capture hardware: StartInput succeeds and frames of a test tone
// become readable as they are fed. False: no microphone at all, not even the host's own (a Windows
// host has one), so a test sees the device without one.
void SetMicrophonePresent(bool present);
void FeedMicrophone(std::size_t frames);
// Renders the synth for `frames` frames and drops the sound: a host without an audio device (the
// headless runner) keeps what the audio publishes moving (a vocal track's words, the meters).
void RenderAudio(std::size_t frames);
// The gain the simulators give the output volume (Device::Audio::OutputVolume), 0 to 1. The speaker is the
// computer's, whose own volume is the rest: the default level (43, -42 dB on a Cardenza, comfortable on headphones)
// plays at unity, a quieter level follows CardenzaHAL's table dB for dB, level 0 is silent, and a louder level stays
// at unity (on the board those are the DAC's last 42 dB; here they would only clip).
float OutputGain();

// A computer on the USB port (Device::USB): plug it in or out, send the device MIDI packets, and take
// what the device sent back.
void SetComputerConnected(bool connected);
void SendComputerMidi(const std::uint8_t packet[4]);
bool TakeDeviceMidi(std::uint8_t packet[4]);
// App messages (Device::USB::ReadAppMessage / WriteAppMessage): the guide page or a test talks to the
// firmware. They work without SetComputerConnected (the browser is the computer).
void SendComputerApp(const std::string& message);
bool TakeDeviceApp(std::string& message);

// A neighbour of Device::Link: there from now on (rssi in dBm), linked with this device or not; its PLAY, STOP and
// tempo. An empty name takes them all away. As loud as one laid on this device (-8 dBm) it raises the question;
// NeighbourAnswers is its user's yes or no (a yes unasked asks).
void SetLinkNeighbour(const std::string& name, int rssi, bool linked);
// A device whose radio does not start (it does by default).
void SetLinkRadio(bool starts);
void NeighbourAnswers(const std::string& name, bool yes);
void NeighbourPlays(bool playing);
void NeighbourTempo(std::uint32_t milliBpm);

}  // namespace CardenzaSim::Input
