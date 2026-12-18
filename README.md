cat > README.md << 'EOF'
# Team 3 - Job Runner (SOC 3010 Term Project)

Team leader: Axmedov Umidjon

| Component | Owner |
|---|---|
| Protocol and client | Shaxina |
| Scheduler and policy | Ilyas Qdirbaev |
| Worker and limits | Asalxon Nishonova |
| Durability and recovery | Axmedov Umidjon |
| Operations and report | Shahrizoda |
| Testing and load | Zumradxon Akbarova |

## Build and run

    make
    ./server <port>
    ./worker <server-host> <server-port> [K]
    ./client <server-host> <server-port> <verb> ...

## Tests

    bash tests/selfcheck.sh     # rows 1-13
    bash tests/load8.sh         # eight clients
    bash tests/hygiene.sh       # zombies and descriptors
    bash tests/crash.sh         # kill -9 recovery

Protocol: PROTOCOL.md. Real bugs: docs/failures.md.
EOF
