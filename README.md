# Traffic Monitoring System (C + SQLite)

This project implements a **client–server traffic monitoring system** written in **C**, using **SQLite** for persistent data storage.  
The system simulates connected vehicles that send real-time traffic data to a central server, which processes the information and distributes relevant updates to all participants.

---

## System Overview

- Each **client** represents a vehicle connected to the system
- A centralized **server** handles multiple concurrent client connections
- Clients periodically send traffic-related data (e.g. speed)
- The server distributes notifications and updates based on user preferences

---

## Project Structure

```text
.
├── client.c              # Client application (vehicle simulation)
├── server.c              # Central server
├── client/               # Client-related files
├── server/               # Server-related files
├── traffic.sqlite        # Pre-populated traffic database
├── users.sqlite          # Users & subscriptions database
├── .env.example          # Environment variables template
├── .gitignore
└── README.md

```

---

## Database

The project uses SQLite databases that are already populated and included in the repository:

- traffic.sqlite – traffic data, streets, incidents, external information
- users.sqlite – user accounts and subscription preferences

No additional database setup is required.
The included databases allow the application to run immediately after compilation.

---

## Data Sources & External APIs

The system integrates external APIs to retrieve real-world information, which is processed and stored locally.

### Weather Data

Weather information is retrieved from a public API (OpenWeatherMap).
The server performs HTTP requests using curl, parses the response, and stores relevant data in SQLite.

Example request:
```bash
curl "https://api.openweathermap.org/data/2.5/weather?q=Iasi&appid=API_KEY"
```

### Streets & Map Data

Street and road data is obtained from OpenStreetMap APIs.

---

## Core functionalities

The system simulates connected vehicles that periodically send their current (simulated) speed to a central server, approximately once per minute. The server collects this information to monitor traffic conditions and can notify drivers about recommended or restricted speeds on specific road segments, for example in case of congestion or reported incidents.

Any client can report a traffic incident (such as an accident on a specific street), which is recorded by the server and immediately broadcast to all connected clients, ensuring real-time awareness among participants.

Clients may also subscribe to receive additional information such as weather updates, sports events, and fuel prices at gas stations. These notifications are sent only to users who have explicitly enabled the corresponding subscriptions.

In addition to the core requirements, the project includes user account creation and persistent storage of subscription preferences using SQLite, allowing users to retain their settings across reconnections. The system also computes a fictitious distance to the nearest gas station, using a simplified calculation intended for demonstration purposes and to illustrate the extensibility of the overall design.
