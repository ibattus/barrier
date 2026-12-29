Added two-way control: with `clientInput = true` in the server's options, a client's own keyboard and
mouse can control the server and the other clients. Push the cursor over the edge of the client's screen
to start. Off by default. The client has to run Linux, either with X11 and XInput 2.2 or with a Wayland
desktop that has the InputCapture portal. A Wayland desktop asks the user for permission the first time.
It works without encryption too, but then the server logs a warning, because other devices on the network
could pretend to be a client.
