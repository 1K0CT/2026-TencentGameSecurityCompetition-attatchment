from collections import deque


MAZE_TEXT = """\
S......#.....
######.###.#.
.....#.....#.
.###.#######.
.#.........#.
.#.#.#####.#.
.#.#.#...#.#.
.#.###.#.###.
.#.....#.#...
.#######.#.##
...#...#.#.#.
##.#.#.#.#.#.
.....#.#....E
"""


def load_maze_from_text(text: str):
	lines = [line.rstrip("\n") for line in text.splitlines() if line.strip()]
	if not lines:
		raise ValueError("Maze file is empty")

	width = len(lines[0])
	for i, row in enumerate(lines):
		if len(row) != width:
			raise ValueError(f"Row {i} has inconsistent width")

	start = None
	end = None
	for r, row in enumerate(lines):
		for c, ch in enumerate(row):
			if ch == "S":
				start = (r, c)
			elif ch == "E":
				end = (r, c)

	if start is None or end is None:
		raise ValueError("Maze must contain both S and E")

	return lines, start, end


def shortest_path(maze, start, end):
	# dr, dc, move-char
	dirs = [(-1, 0, "W"), (1, 0, "S"), (0, -1, "A"), (0, 1, "D")]
	rows = len(maze)
	cols = len(maze[0])

	q = deque([start])
	prev = {start: None}
	move_to = {}

	while q:
		r, c = q.popleft()
		if (r, c) == end:
			break

		for dr, dc, mv in dirs:
			nr, nc = r + dr, c + dc
			if not (0 <= nr < rows and 0 <= nc < cols):
				continue
			if maze[nr][nc] == "#":
				continue
			nxt = (nr, nc)
			if nxt in prev:
				continue
			prev[nxt] = (r, c)
			move_to[nxt] = mv
			q.append(nxt)

	if end not in prev:
		return None, None

	# Rebuild path from end to start.
	path = []
	moves = []
	cur = end
	while cur is not None:
		path.append(cur)
		if cur in move_to:
			moves.append(move_to[cur])
		cur = prev[cur]

	path.reverse()
	moves.reverse()
	return path, "".join(moves)


def main():
	maze, start, end = load_maze_from_text(MAZE_TEXT)
	path, moves = shortest_path(maze, start, end)

	if path is None:
		print("No path found from S to E")
		return

	print(f"Start: {start}")
	print(f"End:   {end}")
	print(f"Shortest steps: {len(path) - 1}")
	print(f"Path (WASD): {moves}")
	print("Path (coordinates):")
	print(path)


if __name__ == "__main__":
	main()
