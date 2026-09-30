#pragma once

// The numeric values are part of the local GetEvents socket protocol
// (GetEvents asks for ChannelType::Input by sending the literal 1), so new
// entries must be appended at the end: inserting Audio before Input shifted
// Input to 2 and silently broke all touch injection.
enum ChannelType { Video, Input, Sensor, Audio, MaxValue };
