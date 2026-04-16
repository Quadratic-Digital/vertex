#!/bin/sh
set -e

# Start the echo server in background
python3 /app/echo_server.py &
APP_PID=$!

# Give the app a moment to bind
sleep 0.5

# Start the agent (foreground — its SIGTERM handler sends drain push)
exec alb-agent &
AGENT_PID=$!

# Forward SIGTERM to both processes
trap "kill $AGENT_PID $APP_PID 2>/dev/null; wait" TERM INT

# Wait for either to exit
wait
