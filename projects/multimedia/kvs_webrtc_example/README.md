# KVS WebRTC Example Project

* [中文](./README_CN.md)

## 1. Overview

This project demonstrates BK7259 running as an Amazon Kinesis Video Streams
WebRTC Master. After the board connects to a Wi-Fi router, it uses an AWS KVS
WebRTC signaling channel and streams local camera audio/video to a web Viewer.
Two media paths are supported:

- LAN P2P mode: the device and the Viewer are on the same LAN, and media flows
  directly (default).
- WAN mode: when the device and the Viewer are on different networks
  (different Wi-Fi/4G/different cities), ICE negotiates and relays media through
  the AWS TURN server.

The project provides:

- AP-side KVS WebRTC Master CLI: `ap_cmd kvs_wb master [channel]`
- TURN path debug command (only for verifying the relay path):
  `ap_cmd kvs_wb relay on|off|status`
- Default channel name: `kvs_doorbell_channel`
- AWS credentials configurable two ways: compile-time default in
  `ap/ap_main.c`, or the runtime CLI `ap_cmd kvs_wb cred <ak> <sk> [region]`
- Verification with the AWS KVS WebRTC Test Page

## 2. Test Environment

- Board: BK7259 family or compatible platform
- Network: board connected to a router with Internet access
- AWS account: Kinesis Video Streams WebRTC enabled, with permission to access
  signaling channels
- Browser: PC browser that can open the AWS KVS WebRTC Test Page
- Serial console: AP console for logs and CLI commands

## 3. Project Layout

```text
kvs_webrtc_example/
├── ap/
│   ├── ap_main.c                       # AP entry, AWS key setup and KVS init
│   ├── config/bk7259_ap/defconfig      # AP config
│   └── kvs_webrtc/
│       ├── kvs_webrtc_cli.c            # kvs_wb CLI
│       ├── kvs_webrtc_master.c         # KVS WebRTC Master
│       └── kvs_common.*                # Common KVS logic
├── cp/
├── partitions/
├── CMakeLists.txt
└── Makefile
```

## 4. Build and Flash

Run from the SDK root:

```bash
cd <SDK_ROOT>
make bk7259 PROJECT=multimedia/kvs_webrtc_example -j$(nproc)
```

Flash the generated firmware with the usual flashing tool. After boot, open the
AP serial console. The commands below are entered from the AP console.

## 5. Usage

### 5.1 Configure AWS Credentials

Two methods are supported and can coexist: a **compile-time default** (edit the
source, applied automatically at boot) and **runtime CLI input** (overrides at
any time).

#### Method A: Compile-time default (edit `ap_main.c`)

Open `ap/ap_main.c` and replace the placeholders in
`kvs_set_aws_credentials_env()` with the actual AWS Access Key and Secret Key:

```c
setenv("AWS_ACCESS_KEY_ID", "YOUR_ACCESS_KEY_ID", 1);
setenv("AWS_SECRET_ACCESS_KEY", "YOUR_SECRET_ACCESS_KEY", 1);
//setenv("AWS_DEFAULT_REGION", "us-west-2", 1);
```

If the signaling channel is not in the default region, also enable and update
`AWS_DEFAULT_REGION`. The IAM key needs Kinesis Video Streams and signaling
channel permissions.

> Note: this method stores the plaintext key in source; be careful not to leak
> this file when committing code.

#### Method B: Runtime CLI input (recommended, no secrets in source)

No source change needed. Set the key from the AP serial console with the
`kvs_wb cred` command (kept in RAM only, not persisted across reboot), then
start the master:

```text
# Set AWS credentials (region optional)
ap_cmd kvs_wb cred <access_key> <secret_key> [region]

# Show current credentials (Secret shown as length only, not echoed)
ap_cmd kvs_wb cred show

# Clear credentials
ap_cmd kvs_wb cred clear
```

Example:

```text
ap_cmd kvs_wb cred AWS_ACCESS_KEY_ID  AWS_SECRET_ACCESS_KEY  AWS_DEFAULT_REGION
ap_cmd kvs_wb master
```

Notes:

- The command uses `setenv`, so it **overrides** the Method A compile-time
  default; use it to switch to another key on the fly.
- The master thread reads the credentials when `ap_cmd kvs_wb master` starts, so
  always run **`cred` before `master`**.
- Since values live in RAM only, **re-run `ap_cmd kvs_wb cred ...` after a
  reboot** (or rely on the Method A compile-time default).

### 5.2 Connect to the Router

After the board boots, connect it to the Wi-Fi router from the AP console:

```text
ap_cmd sta <ssid> <password>
```

The logs should show STA connected and IP acquired. You can also check Wi-Fi
state:

```text
ap_cmd state
```

Make sure the router has Internet access, otherwise AWS signaling, STUN/TURN
and NTP may fail.

### 5.3 Sync NTP Time

KVS WebRTC authentication requires valid system time. After network connection,
run:

```text
ap_cmd uptime
```

With `CONFIG_NTP_SYNC_RTC` enabled, this command triggers NTP sync and prints
logs such as `Get local time from NTP server` and `NTP Time`. If no valid time
is obtained, check Internet access, DNS and NTP reachability first.

### 5.4 Start KVS WebRTC Master

Start with the default channel:

```text
ap_cmd kvs_wb master
```

Or specify a custom channel:

```text
ap_cmd kvs_wb master <channel_name>
```

The default channel is defined in `ap/kvs_webrtc/kvs_webrtc_cli.c`:

```text
kvs_doorbell_channel
```

After startup, check serial logs for `kvs_db_cli`, `KVS Master`, `Signaling`
and `ICE` to confirm signaling and WebRTC connection state.

No extra configuration is required when the Viewer is on a different LAN; ICE
automatically selects the AWS TURN relay. Only when you want to verify the TURN
path separately, run `ap_cmd kvs_wb relay on` before starting the Master to
force relay-only (debug), and `relay off` to restore the default.

### 5.5 Watch from the Web Viewer

Open the AWS KVS WebRTC Test Page in a PC browser:

<https://awslabs.github.io/amazon-kinesis-video-streams-webrtc-sdk-js/examples/index.html>

Configure the web page with the same settings as the device:

1. Enter the same `Access Key ID`, `Secret Access Key` and `Region`.
2. Set `Channel Name` to the device channel, for example `kvs_doorbell_channel`.
3. Select the `Viewer` role.
4. Click `Start Viewer`.

After a successful connection, the browser should display the audio/video stream
from the board. If the channel does not exist, channel create/describe behavior
depends on the permissions of the AWS key being used.

When the Viewer and the device are on the same LAN, media goes over P2P
directly; on different networks it is automatically relayed through the AWS
TURN server. Neither case requires extra configuration.

## 6. Diagnostics

- `AWS_ACCESS_KEY_ID must be set` or `AWS_SECRET_ACCESS_KEY must be set`: check
  that the placeholders in `ap/ap_main.c` were replaced (then rebuild and flash),
  or set them before starting the master with
  `ap_cmd kvs_wb cred <ak> <sk> [region]`; use `ap_cmd kvs_wb cred show` to
  confirm the current values.
- Authentication failed or AWS request denied: check key, region, IAM
  permissions and RTC/NTP time.
- Web Viewer cannot connect: make sure key, region and channel match exactly on
  both web page and device.
- ICE connection failed: make sure the router allows Internet access and does
  not block UDP, STUN/TURN or WebSocket connections.
- No media from device: confirm `ap_cmd kvs_wb master` started successfully,
  then check `KVS Master`, `Signaling` and `ICE` logs.

## 7. Quick Start

This chapter provides two complete test flows by network environment; each
section includes both device-side and web Viewer operations.

### 7.1 LAN P2P Mode

The device and the Viewer are on the same router/LAN, and media flows directly
over P2P (default policy).

#### 7.1.1 Device Side

```text
# Connect to the router
ap_cmd sta <ssid> <password>

# Sync and print NTP/RTC time (AWS authentication requires a valid clock)
ap_cmd uptime

# Set AWS credentials at runtime (optional, overrides the compile-time
# default; region optional)
ap_cmd kvs_wb cred <access_key> <secret_key> [region]

# Start KVS WebRTC Master (default channel kvs_doorbell_channel)
ap_cmd kvs_wb master
```

After startup, watch the serial logs to confirm the signaling and WebRTC
connection state.

#### 7.1.2 Web Viewer

```text
# Connect the Viewer PC to the same router as the device (Master) so that
# both are on the same LAN

# Open the AWS KVS WebRTC Test Page (link in section 5.5) and configure:
  1. Enter the same `Access Key ID`, `Secret Access Key`, `Region` and
     `Channel Name` as the device
  2. The device sends audio encoded with G711A (PCMA): expand `Advanced` on
     the test page and check `Audio/PCMA` under `Audio Codecs Allowed`

# Click `Start Viewer` to start watching
```

### 7.2 WAN Mode

When the device and the Viewer are on different networks (for example, the
device uses 4G or another Wi-Fi while the Viewer is in another city/network),
P2P direct connection is unavailable, and ICE automatically negotiates and
relays media through the AWS TURN server.

#### 7.2.1 Device Side

```text
# Connect to a router with Internet access
ap_cmd sta <ssid> <password>

# Sync and print NTP/RTC time (AWS authentication requires a valid clock)
ap_cmd uptime

# Set AWS credentials at runtime (optional, overrides the compile-time
# default; region optional)
ap_cmd kvs_wb cred <access_key> <secret_key> [region]

# Start KVS WebRTC Master (default channel kvs_doorbell_channel)
ap_cmd kvs_wb master
```

Both the device and the Viewer must be able to reach the Internet and AWS
services (signaling, STUN/TURN).

To verify separately whether the TURN path works (debug only), force relay-only
candidates before starting the Master:

```text
ap_cmd kvs_wb relay on      # force TURN relay candidates only (debug)
ap_cmd kvs_wb master
ap_cmd kvs_wb relay status  # show the current ICE transport policy
ap_cmd kvs_wb relay off     # restore the default P2P-preferred policy
```

The `relay` command only changes the in-memory ICE transport policy and reverts
to the default (P2P preferred) after a power cycle or reboot.

#### 7.2.2 Web Viewer

```text
# The Viewer does not need to be on the same LAN as the device (it can use
# different Wi-Fi/4G/another city)

# Open the AWS KVS WebRTC Test Page (link in section 5.5) and configure:
  1. Enter the same `Access Key ID`, `Secret Access Key`, `Region` and
     `Channel Name` as the device
  2. The device sends audio encoded with G711A (PCMA): expand `Advanced` on
     the test page and check `Audio/PCMA` under `Audio Codecs Allowed`

# Click `Start Viewer` to start watching
```
