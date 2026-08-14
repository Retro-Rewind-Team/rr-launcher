# rr-launcher network modules

Starter modular structure for the Wii/Retro Rewind launcher.

- private_port.c/.h: recovered arithmetic
- upnp.c/.h: SSDP discovery + UPnP API skeleton
- stun.c/.h: minimal STUN Binding Request
- nat_test.c/.h: NAT-test orchestration
- network_example.c: integration example

Recovered arithmetic:

    private_port = 22000 + (value % 1000)

The semantic origin of `value` is deliberately not guessed here.

IMPORTANT:
This is a starter implementation, not a drop-in guarantee for the current
rr-launcher tree. UPnP still needs device-description XML parsing and SOAP
AddPortMapping/DeletePortMapping. STUN currently provides the first diagnostic
layer; inbound, hole punching and P2P require a cooperating test server.

Suggested UI:

Options
└── Extras
    └── Perform NAT Test

        STUN 1&1       ✓
          Public IP:   xxx.xxx.xxx.xxx
          Public Port: 42137

        STUN Google    ✓
          Public IP:   xxx.xxx.xxx.xxx
          Public Port: 42137

        NAT Test       ✓ SUCCESS
          UDP outbound       PASS
          UDP inbound        PASS
          Hole punching      PASS
          P2P connectivity   PASS
