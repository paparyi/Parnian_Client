# Parnian_Client

A PC program that updates the firmware of an STM32 card over the network (TCP, port 23). You give it the card's IP address, the card type and two Intel HEX files (app1 and app2). It asks the card which app is running, sends the other one line by line, and then asks the card to switch to the new firmware.

- Current version: **3.4**, in [`par_client3.4.c`](par_client3.4.c)
- Full manual: [user guide (PDF)](docs/firmware-update-client-user-guide.pdf)

## Features

- Runs on Linux and Windows from one source file.
- Picks the right HEX file by itself: `RS1` from the card means app1 is running, so app2 is sent. `RS2` means the opposite.
- Reads the firmware ID (card type and version) from the HEX file and compares the card type before sending. Old firmware without an ID is still accepted, without this check.
- Waits for the card to confirm each line before it sends the next one.
- Shows the progress as a percentage of confirmed lines.
- Stops waiting when the card is silent: 10 seconds for the start reply, 60 seconds for each line.
- Returns exit code 0 on success and a non-zero code on failure, so another program can call it.

## Build

Linux:

    gcc par_client3.4.c -o par_client

Windows (MinGW):

    gcc par_client3.4.c -o par_client.exe -lws2_32

## How to use it

    ./par_client <IP> <card type> <app1 hex file> <app2 hex file>

Example:

    ./par_client 192.168.1.50 D3 app1_SEC1.hex app2_SEC2.hex

| # | Argument | What to give |
|---|---|---|
| 1 | IP | IPv4 address of the card, not a host name |
| 2 | Card type | `D3` (MPC800), `C3` (TR6100) or `D9` (Regen) |
| 3 | App1 HEX file | The file built for app1 |
| 4 | App2 HEX file | The file built for app2 |

Always give both files, app1 first. The program does not detect swapped files.

The update was accepted when you see `Switch request (chbol) sent.` and the exit code is 0. The program does not read a reply after `chbol`, so check on the card that the new version is running.

## Errors the program guards against

On any error below, the program prints the reason, stops, and does not send the switch request. A failure shows as exit code 255 on Linux and -1 on Windows.

### Before the transfer

| Problem | What the program does |
|---|---|
| Wrong number of arguments, unknown card type or invalid IP | Stops before it connects |
| A HEX file is missing or cannot be read | Opens both files before it contacts the card |
| The card cannot be reached | Prints `faild to connect` |
| The card does not answer the start request | Gives up after 10 seconds |
| The HEX file is for another card type | Compares the ID in the file with the card type you gave |

### During the transfer

| Problem | What the program does |
|---|---|
| The card stops answering | Gives up 60 seconds after the last line sent |
| The connection is lost | Reports the line where it happened |
| A line is lost or out of order | Checks that the confirmed line number is the one it sent |
| The HEX file is not complete | Requires the end-of-file confirmation (`EF`) before it asks for the switch |
| The card reports an error | Prints the card error and the line number |

If something fails after the start request, the program tries to send `TRY` to put the card back to idle.

### Errors reported by the card

| Code | Meaning |
|---|---|
| E0 | Flash erase failed |
| E1 | The card received no data for 40 seconds |
| E2 | Wrong target: the device is not an STM32F429 |
| E3 | The image does not start in the expected flash region (0x0800xxxx) |
| E4 | Invalid HEX line, checksum error or incomplete line |
| E5 | Flash programming failed |
| E6 | The boot bank could not be changed. An E6 sent after `chbol` is not shown |

The [user guide](docs/firmware-update-client-user-guide.pdf) lists every message and what to do about it.

## Left to implement

- [ ] **Whole-flash verification.** Check the complete image in flash with a hash or checksum before switching. Today only the individual lines are checked.
- [ ] **Retry count for connection timeouts.** Try to connect a set number of times. Today the program stops after the first failure.
- [ ] **Log file.** Write the failure state to a file. Today errors are only printed on the screen.

## Older versions

- Version 3.1: branch [`paparyi-client_ver3.1`](https://github.com/paparyi/Parnian_Client/tree/paparyi-client_ver3.1)
- Version 2: branch [`paparyi-ver1`](https://github.com/paparyi/Parnian_Client/tree/paparyi-ver1)
