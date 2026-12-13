Rails.application.routes.draw do
  get "users/:id", to: "users#show"
  root "users#hello"
end
