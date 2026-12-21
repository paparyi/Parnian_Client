# Parnian_Client
This is a firmware-update client that connects to an STM32 card over TCP (port 23), asks which flash bank is active, and picks the matching Intel HEX file (app1 or app2). It checks the card type and version, sends the file line by line with acknowledgements, and finishes by sending chbol to switch the boot bank.
