require "test_helper"

class UsersControllerTest < ActionDispatch::IntegrationTest
  setup { User.create!(id: 2, name: "user2", email: "user2@example.com", created: 1_700_000_002) }

  test "user" do
    get "/users/2"
    assert_equal '{"id":2,"name":"user2","email":"user2@example.com","created":1700000002}', response.body
  end

  test "missing" do
    get "/users/9"
    assert_response :not_found
  end
end
