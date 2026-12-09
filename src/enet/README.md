# ENet 1.3.18

The online VS transport (src/netplay_net.c) runs on ENet: reliable, ordered
messages and unreliable, latest-wins snapshots over one UDP socket.

Copied unchanged from https://github.com/lsalzman/enet, tag `v1.3.18`
(commit 2662c0d): the library's .c files, `include/enet/`, and `LICENSE`
(MIT). CMakeLists.txt builds it as the static library `enet`.
