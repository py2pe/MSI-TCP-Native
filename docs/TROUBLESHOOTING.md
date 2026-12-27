# Troubleshooting

## Build succeeds but no reception

Check the SDRs: `lsusb -d 1df7:2500`.
Check executable: `/opt/msi-sdr/bin/msi_tcp_native_v02 -h`.
Check linkage: `ldd /opt/msi-sdr/bin/msi_tcp_native_v02 | grep -E 'miri|not found'`.
Check ownership conflicts: `pgrep -af 'msi_tcp|miri_sdr|rsp_tcp'`.
WebSDR must connect to `127.0.0.1` and the expected TCP port.
The hardware is not opened until a TCP client connects.

## Waterfall blank

Check for `PRIMEIRO BUFFER USB`, `PRIMEIRO BLOCO IQ`, `TX=`, `drops_queue`, and `usb_lost` in stderr/journal.
Running processes and TCP connectivity do not by themselves prove valid IQ data.

## Buffer drops

`drops_queue` is cumulative; verify that it does not grow during sustained reception.
`usb_lost=0` does not rule out application queue losses.
This beta showed startup queue drops in user testing.

## USB firmware

The libmirisdr-6 project may load MSI2500-PPS into volatile device memory.
`usbreset` does not guarantee actual power removal.
Do NOT write EEPROM or flash as part of installation.

## Receiver numbering

Receiver indices may change after USB reconnects. Multiple generic receivers can share identical USB serials.
Validate device-to-antenna mapping before enabling startup services.

## Gain, filters and sample rates

`-g 6.0` requests 60 dB (value multiplied by 10).
`-w 1536000` requests 1.536 MHz analog bandwidth.
`-s 512000` or `-s 1024000` controls the TCP output rate; hardware input remains at 2.048 MS/s.
