# Parnian_Client
This is a firmware-update client that connects to an STM32 card over TCP (port 23), asks which flash bank is active, and picks the matching Intel HEX file (app1 or app2). It checks the card type and version, sends the file line by line with acknowledgements, and finishes by sending chbol to switch the boot bank.

## Build (Linux)

    gcc -Wall -o fw_client src/fw_client.c

## Run

    ./fw_client <IP> <card_type> <app_SEC1.hex> <app_SEC2.hex>

Card types: `D3` (MPC800), `C3` (TR6100), `D9` (Regen).

## Versions

Tags `v2.0` and `v3.1`. Firmware images are not stored in this repository.

## Current limitations

- **No client timeout.** If the card stays silent and keeps the connection open, the client waits indefinitely.
- **No progress percentage.** Only the number of the line being sent is shown.

## Errors and actions

Unless noted, on an error the client prints a message, stops with exit code 255, does not retry and does not send `chbol`.

### Client errors

| Message | Cause | What to do |
|---|---|---|
| `Invalid number of arguments` | Not exactly four arguments | Give IP, card type and both HEX files |
| `the cardtype is not valid(just 0x419 or 0x409)` | Card type is not `D3`, `C3` or `D9` (the message text is outdated) | Use `D3`, `C3` or `D9` |
| `invalid IP address or the ip is not in range` | Not a valid IPv4 address | Correct the address |
| `faild to connect` | Socket or connection failed | Check card power, network, IP and port 23 |
| `sending failed` | Data could not be sent | Check the network, run again |
| `No reply` | Failed to receive the 3-byte bank reply | Check the card, run again |
| `the hex files are not found(...)` | Selected HEX file cannot be opened | Check the file path |
| `Unknown reply from server` | Unexpected reply to a line | Check the card firmware, run again |
| `connection closed` | Connection lost or receive failed during transfer | Check the network, run again |
| `imcompatible line number that sent and ack no prefix` | Card acknowledged a different line number | Run again |

`timeout hited` is defined but cannot occur, because no timeout is set. If the magic number is not found, a warning is printed and the update **continues**.

### Card errors (recognised during file transfer)

| Code | Meaning | What to do |
|---|---|---|
| E0 | Flash erase failed | Run again; if it repeats, check the card |
| E1 | Card received no data for 40 s | Check the network, run again |
| E2 | Device is not an STM32F429 | Use the correct card |
| E3 | Image does not start in 0x0800xxxx | Check the HEX file and linker address |
| E4 | Invalid HEX line or incomplete-line timeout | Rebuild or recopy the HEX file, check the network |
| E5 | Flash programming failed; update aborted | Run again; if it repeats, check the card |
| E6 | Boot bank not changed; old firmware keeps running | Check the active bank and version on the card |

The client does not read any reply after `chbol`, so an E6 sent at that step is not shown.
