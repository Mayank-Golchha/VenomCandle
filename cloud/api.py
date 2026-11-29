# openssl rand -hex 32
admin_token = "2f9be30bedc238f522eb82b2b338a79a6887d3a4fe11a8fd03ac34d5016e24b6"


# curl http://34.47.174.91/healthz
# PS D:\Project\CloudComputing\IT_Workshop_Assignments\StockScanner> $token = "eyJhbGciOiJSUzI1NiIsImtpZCI6IjkwNGIwZjkxYmU2ZWIwODY3ZGFiYmFhYjU4N2RmYzJlMzNmMDBhMjQiLCJ0eXAiOiJKV1QifQ.eyJuYW1lIjoiTmlnaHRTa3kiLCJwaWN0dXJlIjoiaHR0cHM6Ly9saDMuZ29vZ2xldXNlcmNvbnRlbnQuY29tL2EvQUNnOG9jSklRNXFDWlZXSW0zU1lnMXFJOGZzWGZvbkZya3MwU3QyLWFsSzU0NTc2d1NwQVRWaz1zOTYtYyIsImlzcyI6Imh0dHBzOi8vc2VjdXJldG9rZW4uZ29vZ2xlLmNvbS92ZW5vbWNhbmRsZS1jMGMwNiIsImF1ZCI6InZlbm9tY2FuZGxlLWMwYzA2IiwiYXV0aF90aW1lIjoxNzkzODEzNDAzLCJ1c2VyX2lkIjoiRFBib2dUTWdwYlJEVVJnRTNsb3hJckg1VzcyMiIsInN1YiI6IkRQYm9nVE1ncGJSRFVSZ0UzbG94SXJINVc3MjIiLCJpYXQiOjE3OTM4MTM0MDMsImV4cCI6MTc5MzgxNzAwMywiZW1haWwiOiJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iLCJlbWFpbF92ZXJpZmllZCI6dHJ1ZSwiZmlyZWJhc2UiOnsiaWRlbnRpdGllcyI6eyJnb29nbGUuY29tIjpbIjExMjU0NDM5NDU2NDM2NDI3NjcwNCJdLCJlbWFpbCI6WyJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iXX0sInNpZ25faW5fcHJvdmlkZXIiOiJnb29nbGUuY29tIn19.bf9pvRRy6as5cac0f8boFk-Twbi3-Sqoapf0RO7jduY2pRkVXYyBc9qHSVhi_DWBzF2XXNpt0QxxwSG79TtthOWvqYjRG5kAEg6mu48R7l3af95RsdQYUCe87XsYF5JcGAelcKEdROpuwNGI7jtuM7AKsUl_KD1xw_xv0Ktk8X4ddq6OcYumfaoWPolZX0VsujyJ7h3DDCKQGxIuOMdjfD2HNcu5MuoMQCbQfdwPRyP45d0p-H9jbTSScIYfe8wAIquqSlMJCcFJX5LRmw9T8ETd49DPWhvgf1NOpPyzjmVefVpv0eZpVpY_D_CkgrM45sJ9CwmwY6nY9xwRUMQlqQ"


# to fetch all ticks
# $token = "YOUR_FIREBASE_ID_TOKEN"
# $base = "http://34.47.174.91/ticks/NSE:HDFCBANK-EQ"
# $date = "2026-11-04"

# $offset = 0
# $limit = 50000
# $allTicks = @()

# do {
#     $url = "${base}?date=${date}&limit=${limit}&offset=${offset}"

#     $response = Invoke-RestMethod -Uri $url -Headers @{
#         Authorization = "Bearer $token"
#     }

#     $allTicks += $response.rows

#     Write-Host "Fetched $($response.count) ticks | Total: $($allTicks.Count)"

#     $offset = $response.next_offset
# } while ($null -ne $offset)

# Write-Host "Total ticks fetched: $($allTicks.Count)"



# curl.exe -i -H "Authorization: Bearer $token" "http://34.47.174.91/ticks/NSE:HDFCBANK-EQ?date=2026-11-04&limit=10"

# eyJhbGciOiJSUzI1NiIsImtpZCI6IjkwNGIwZjkxYmU2ZWIwODY3ZGFiYmFhYjU4N2RmYzJlMzNmMDBhMjQiLCJ0eXAiOiJKV1QifQ.eyJuYW1lIjoiTmlnaHRTa3kiLCJwaWN0dXJlIjoiaHR0cHM6Ly9saDMuZ29vZ2xldXNlcmNvbnRlbnQuY29tL2EvQUNnOG9jSklRNXFDWlZXSW0zU1lnMXFJOGZzWGZvbkZya3MwU3QyLWFsSzU0NTc2d1NwQVRWaz1zOTYtYyIsImlzcyI6Imh0dHBzOi8vc2VjdXJldG9rZW4uZ29vZ2xlLmNvbS92ZW5vbWNhbmRsZS1jMGMwNiIsImF1ZCI6InZlbm9tY2FuZGxlLWMwYzA2IiwiYXV0aF90aW1lIjoxNzkzODUzNDI0LCJ1c2VyX2lkIjoiRFBib2dUTWdwYlJEVVJnRTNsb3hJckg1VzcyMiIsInN1YiI6IkRQYm9nVE1ncGJSRFVSZ0UzbG94SXJINVc3MjIiLCJpYXQiOjE3OTM4NTM0MjQsImV4cCI6MTc5Mzg1NzAyNCwiZW1haWwiOiJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iLCJlbWFpbF92ZXJpZmllZCI6dHJ1ZSwiZmlyZWJhc2UiOnsiaWRlbnRpdGllcyI6eyJnb29nbGUuY29tIjpbIjExMjU0NDM5NDU2NDM2NDI3NjcwNCJdLCJlbWFpbCI6WyJtYXlhbmsyMDA0NDAwMkBnbWFpbC5jb20iXX0sInNpZ25faW5fcHJvdmlkZXIiOiJnb29nbGUuY29tIn19.h7Ozm8CPBZhCUN7onkPajkX8dL9cc6PcKeyuGDbiO_fIg8ZVkwe-N4Y2XKnLZouir9Awv__gA0drExlOU9Afp4K2g5vdRtXiqLXC5IVVa6yYqSD7L8yAi2vT0khpzD1_Uh9DU7oPVFKayUY4-OrHT21ryq1s6xxayKIq_vqPKHjJStwC9TzdYzIYDp_yeopfxZzRXOoNZ73H8G3DJPay5CHu6d7-96Uw440FI-STpzHF790vq3RFMlZMitMooWPtVSO9u0Mhm2mHEl_SrO5kfXRHsLxEllrS9XiV9HjR1G4h5oy-I0TL2JE4n-DQmyB5cjuDb6l8xUrGSpQqJg7COw
