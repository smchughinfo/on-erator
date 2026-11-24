#!/bin/bash
# Start Claude Code in a detached tmux session (inside WSL) with Remote Control enabled, so your AI agent is
# already waiting when you connect from your phone after the PC has booted and logged in.
#
# Requires: WSL with tmux and the Claude Code CLI installed. Edit WORKDIR to the folder you want the agent to
# start in. NOTE: --dangerously-skip-permissions lets the agent act without asking - only use it on a machine
# and in a folder you're comfortable giving that much freedom.
WORKDIR="${WORKDIR:-$HOME}"
SESSION="claude-remote-$(date +%s)"
tmux new-session -d -s "$SESSION"
tmux send-keys -t "$SESSION" "cd \"$WORKDIR\"" Enter
sleep 5
tmux send-keys -t "$SESSION" "claude --dangerously-skip-permissions" Enter
sleep 20
tmux send-keys -t "$SESSION" "/remote-control" Enter
tmux attach -t "$SESSION"
