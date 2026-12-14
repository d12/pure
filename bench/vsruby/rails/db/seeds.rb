User.upsert_all((1..10_000).map { |i| { id: i, name: "user#{i}", email: "user#{i}@example.com", created: 1_700_000_000 + i } })
